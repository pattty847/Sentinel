#include "SecFinancialOverview.hpp"
#include "SecStatementChart.hpp"
#include "SecStatementsDialog.hpp"
#include "SecUi.hpp"
#include "TableChrome.hpp"
#include <QTableWidget>

namespace secFinancials {
namespace {
class Highlights final : public QTableWidget {
public:
    explicit Highlights(const QList<QDate>& dates) : m_dates(dates) {
        setColumnCount(4);
        setHorizontalHeaderLabels({"Metric", "Trend", dates.value(dates.size() - 2).toString(Qt::ISODate),
                                   dates.last().toString(Qt::ISODate)});
        for (int i : {2, 3}) horizontalHeaderItem(i)->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        horizontalHeaderItem(1)->setTextAlignment(Qt::AlignCenter);
        horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
        setColumnHidden(2, true);
        horizontalHeader()->hide();
    }

    void add(const Line& line, Cadence cadence) {
        const int row = rowCount();
        insertRow(row);
        const QMap<QString, QString> shortNames{
            {"operating_cash_flow", "Operating cash"}, {"current_liabilities", "Current liab."},
            {"cash_equivalents", "Cash & equiv."}, {"capex", "Capex"}, {"dep_amort", "Dep. & amort."},
            {"operating_income", "Operating inc."}, {"sbc", "Stock comp."}, {"total_liabilities", "Liabilities"}};
        auto* label = new QTableWidgetItem(shortNames.value(line.metric, line.label));
        label->setData(Qt::UserRole, line.metric);
        label->setToolTip(line.label + " · " + unitName(line.unit));
        setItem(row, 0, label);
        auto* spark = new StatementChart;
        spark->setLine(line, cadence, m_dates);
        setCellWidget(row, 1, spark);
        for (int column : {2, 3}) {
            const auto date = m_dates.value(m_dates.size() + column - 4);
            const auto point = line.series(cadence).value(date);
            const auto number = point["value"].toDouble();
            const auto suffix = point["derived"].toBool() ? "*" : "";
            auto* value = new QTableWidgetItem(point.isEmpty() ? QStringLiteral("—") : compact(number) + suffix);
            value->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            if (number < 0) value->setForeground(theme::negative().lighter(120));
            const auto tooltip = line.label + " · " + date.toString(Qt::ISODate) + " · "
                + (point.isEmpty() ? QStringLiteral("Unavailable")
                    : exact(number) + " " + unitName(line.unit) + (point["derived"].toBool() ? " · Derived" : " · Reported"));
            value->setToolTip(tooltip);
            value->setData(Qt::AccessibleTextRole, tooltip);
            setItem(row, column, value);
        }
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QTableWidget::resizeEvent(event);
        const bool wide = width() >= 478 && m_dates.size() > 1;
        setColumnHidden(2, !wide);
        horizontalHeader()->setVisible(wide);
    }

private:
    QList<QDate> m_dates;
};
} // namespace

Overview::Overview(const Report& report)
    : m_report(report), m_cadence(report.ends({}, Cadence::Annual).isEmpty() ? Cadence::Quarterly : Cadence::Annual) {
    setObjectName("secFinancialOverview");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(5);
    auto* heading = new QHBoxLayout;
    const auto dates = report.ends({}, m_cadence);
    QString title = "Latest values";
    if (!dates.isEmpty()) {
        title = m_cadence == Cadence::Annual ? "Annual" : "Quarterly";
        title += " · " + dates.last().toString(Qt::ISODate);
    }
    auto* date = new QLabel(title);
    date->setStyleSheet(theme::themed("color:@text; font-weight:600;"));
    heading->addWidget(date, 1);
    auto* open = secUi::action(dates.isEmpty() ? "All values" : "Compare periods", "secComparePeriods");
    open->setStyleSheet(open->styleSheet() + theme::themed("QPushButton {background:@primary;}"));
    heading->addWidget(open);
    layout->addLayout(heading);
    if (dates.isEmpty()) {
        layout->addWidget(latestValues(report, true), 1);
        auto* note = new QLabel("Comparison unavailable. Open all values for units and forms.");
        note->setStyleSheet(theme::themed("color:@text3;"));
        note->setWordWrap(true);
        layout->addWidget(note);
        connect(open, &QPushButton::clicked, this, [this] { compare({}); });
        return;
    }

    auto* table = new Highlights(dates);
    table->setObjectName("secHighlights");
    table->setAccessibleName("Financial highlights for " + title);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setFrameShape(QFrame::NoFrame);
    table->setWordWrap(false);
    table->setShowGrid(false);
    tableChrome::apply(table);
    table->setStyleSheet(theme::themed(
        "QTableView {background:@surface; color:@text; selection-background-color:@sel;}"
        "QTableView::item {padding:0px 5px; border:0px; border-bottom:1px solid @divider;}"
        "QTableView::item:selected {background:@sel; color:@text;}"));
    table->verticalHeader()->hide();
    table->verticalHeader()->setMaximumSectionSize(28);
    table->verticalHeader()->setDefaultSectionSize(27);
    QList<const Line*> highlights;
    for (const auto* key : {"revenue", "net_income", "diluted_eps", "total_assets", "operating_cash_flow"})
        for (const auto& line : report.lines)
            if (line.metric == key && !line.series(m_cadence).isEmpty()) highlights << &line;
    for (const auto& line : report.lines) {
        if (!highlights.contains(&line) && !line.series(m_cadence).isEmpty()) highlights << &line;
    }
    for (const auto* line : highlights) table->add(*line, m_cadence);
    table->setCurrentCell(0, 0);
    layout->addWidget(table, 1);
    auto* legend = new QLabel("USD · EPS in USD/share · shares · * derived");
    legend->setStyleSheet(theme::themed("color:@text3; font-size:11px;"));
    layout->addWidget(legend);
    auto activate = [this, table] {
        if (table->currentRow() >= 0) compare(table->item(table->currentRow(), 0)->data(Qt::UserRole).toString());
    };
    connect(open, &QPushButton::clicked, this, activate);
    connect(table, &QTableWidget::cellActivated, this, activate);
}

void Overview::compare(const QString& metric) {
    if (!m_dialog) m_dialog = new StatementsDialog(m_report, this);
    m_dialog->showMetric(metric, m_cadence);
}
} // namespace secFinancials
