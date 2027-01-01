#include "SecFinancialOverview.hpp"
#include "SecStatementsDialog.hpp"
#include "SecUi.hpp"
#include "TableChrome.hpp"
#include <QKeyEvent>
#include <QLocale>
#include <QScrollBar>
#include <QTableWidget>
#include <algorithm>
#include <array>
#include <cmath>

namespace secFinancials {
namespace {
enum Column { metricColumn, priorColumn, latestColumn, changeColumn };

QString iso(const QDate& date) { return date.toString(Qt::ISODate); }

// Statement order: each line sits beside the lines that explain it.
int rank(const Line& line) {
    static const QStringList order{
        "revenue", "cost_of_revenue", "gross_profit", "rnd_expense", "operating_income", "net_income",
        "diluted_eps", "basic_eps", "diluted_shares",
        "operating_cash_flow", "capex", "fcf", "dep_amort", "sbc",
        "cash_equivalents", "current_assets", "total_assets",
        "current_liabilities", "total_liabilities", "stockholders_equity"};
    const auto index = order.indexOf(line.metric);
    return int(index < 0 ? order.size() : index);
}

// The same metric in decreasing length. The table shows the longest that fits.
QStringList namesFor(const Line& line) {
    static const QMap<QString, QString> shortNames{
        {"cost_of_revenue", "Cost of rev."}, {"operating_income", "Operating inc."},
        {"operating_cash_flow", "Operating cash"}, {"capex", "Capex"}, {"dep_amort", "Dep. & amort."},
        {"sbc", "Stock comp."}, {"cash_equivalents", "Cash & equiv."},
        {"current_liabilities", "Current liab."}, {"total_liabilities", "Liabilities"}};
    QStringList names{line.label, shortNames.value(line.metric, line.label)};
    if (line.unit == "USD/shares") names.prepend(line.label + " (" + unitName(line.unit) + ")");
    return names;
}

QString observation(const QDate& date, const QJsonObject& point, const QString& unit) {
    if (point.isEmpty()) return iso(date) + " · Unavailable";
    const auto scope = valueScope(point);
    return iso(date) + " · " + exact(point["value"].toDouble()) + " " + unit
        + (point["derived"].toBool() ? " · Derived" : " · Reported") + (scope.isEmpty() ? "" : " · " + scope);
}

// Latest minus prior, only when both dates have an observation.
std::optional<double> difference(const QJsonObject& prior, const QJsonObject& latest) {
    if (prior.isEmpty() || latest.isEmpty()) return {};
    const double from = prior["value"].toDouble(), to = latest["value"].toDouble();
    if (!std::isfinite(to - from)) return {};
    // Keep the decimals of the two amounts. In binary, 4.02 - 3.12 is 0.8999999999999999.
    qsizetype decimals = 0;
    for (double value : {from, to}) {
        const auto digits = QString::number(value, 'f', QLocale::FloatingPointShortest);
        if (const auto dot = digits.indexOf('.'); dot >= 0) decimals = std::max(decimals, digits.size() - dot - 1);
    }
    return QString::number(to - from, 'f', int(decimals)).toDouble();
}

class Highlights final : public QTableWidget {
public:
    explicit Highlights(const QList<QDate>& dates) : m_prior(dates.value(dates.size() - 2)), m_latest(dates.last()) {
        setColumnCount(4);
        setHorizontalHeaderLabels({"Metric", "Prior\n" + iso(m_prior), "Latest\n" + iso(m_latest), "Change"});
        for (int column : {priorColumn, latestColumn, changeColumn})
            horizontalHeaderItem(column)->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
        horizontalHeader()->setFixedHeight(34);
    }

    void add(const Line& line, Cadence cadence) {
        const int row = rowCount();
        insertRow(row);
        m_names.append(namesFor(line));
        const auto unit = unitName(line.unit);
        const auto prior = line.series(cadence).value(m_prior), latest = line.series(cadence).value(m_latest);
        const auto priorText = observation(m_prior, prior, unit), latestText = observation(m_latest, latest, unit);
        const auto change = difference(prior, latest);
        const QString sign = change.value_or(0) > 0 ? "+" : "";
        const bool derived = change && (prior["derived"].toBool() || latest["derived"].toBool());
        const QString changeText = change ? sign + exact(*change) + " " + unit + (derived ? " · From derived values" : "")
                                          : QStringLiteral("unavailable");

        // The Prior column can be hidden, so the other cells carry its amount too.
        const auto priorLine = m_prior.isValid() ? "\nPrior " + priorText : QString();
        const auto changeLine = m_prior.isValid() ? "\nChange " + changeText : QString();
        put(row, metricColumn, m_names.last().first(),
            line.label + " · " + unit + "\nLatest " + latestText + priorLine + changeLine);
        item(row, metricColumn)->setData(Qt::UserRole, line.metric);
        putAmount(row, priorColumn, prior, line.label + " · " + priorText);
        putAmount(row, latestColumn, latest, line.label + " · " + latestText + priorLine);
        put(row, changeColumn, change ? sign + compact(*change) + (derived ? "*" : "") : QStringLiteral("—"),
            line.label + " · Change " + changeText + "\nLatest " + latestText + priorLine);
        if (!change) item(row, changeColumn)->setForeground(theme::text3());
    }

protected:
    // On macOS, Qt's item views use Return to edit and never to activate.
    void keyPressEvent(QKeyEvent* event) override {
        const bool enter = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter;
        const bool plain = (event->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier;
        if (!enter || !plain || !currentIndex().isValid()) {
            QTableWidget::keyPressEvent(event);
            return;
        }
        event->accept();
        if (!event->isAutoRepeat()) emit activated(currentIndex());
    }
    void resizeEvent(QResizeEvent* event) override {
        QTableWidget::resizeEvent(event);
        fitColumns();
    }
    void changeEvent(QEvent* event) override {
        QTableWidget::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) fitColumns();
    }

private:
    void put(int row, int column, const QString& text, const QString& description) {
        auto* cell = new QTableWidgetItem(text);
        cell->setToolTip(description);
        cell->setData(Qt::AccessibleTextRole, QString(description).replace('\n', " · "));
        if (column != metricColumn) cell->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        setItem(row, column, cell);
    }

    void putAmount(int row, int column, const QJsonObject& point, const QString& description) {
        const auto value = point["value"].toDouble();
        put(row, column, point.isEmpty() ? QStringLiteral("—") : compact(value) + (point["derived"].toBool() ? "*" : ""),
            description);
        auto* cell = item(row, column);
        if (column == latestColumn) {
            QFont strong; // Only the weight is set, so the family follows the font preference.
            strong.setWeight(QFont::DemiBold);
            cell->setFont(strong);
        }
        if (value < 0) cell->setForeground(theme::negative().lighter(120));
        else if (point.isEmpty() || column == priorColumn) cell->setForeground(theme::text3());
    }

    // Amounts always get their full width. A narrow table gives up the Prior
    // column first, then Change. Metric names use whatever is left.
    void fitColumns() {
        if (rowCount() == 0) return;
        const auto advance = [](const QFont& font, const QString& text) {
            return int(std::ceil(QFontMetricsF(font).horizontalAdvance(text)));
        };
        int current = 0, shortest = 0, longest = 0;
        for (int row = 0; row < rowCount(); ++row) {
            current = std::max(current, advance(font(), item(row, metricColumn)->text()));
            shortest = std::max(shortest, advance(font(), m_names[row].last()));
            longest = std::max(longest, advance(font(), m_names[row].first()));
        }
        const int padding = sizeHintForColumn(metricColumn) - current;

        // The header style paints at 11 px, but the header widget can keep the
        // application font. Fit both without adding spare width to the larger one.
        const QFont inherited = horizontalHeader()->font();
        QFont painted = inherited;
        painted.setPixelSize(11);
        int caption = 0;
        for (const auto& text : {QStringLiteral("Change vs"), iso(m_prior), iso(m_latest)})
            caption = std::max({caption, advance(painted, text) + 12, advance(inherited, text) + 8});
        std::array<int, 4> widths{};
        for (int column : {priorColumn, latestColumn, changeColumn})
            widths[column] = std::max(sizeHintForColumn(column), caption);

        int rest = viewport()->width() - widths[latestColumn];
        const auto fits = [&](int column) {
            if (!m_prior.isValid() || rest - widths[column] < shortest + padding) return false;
            rest -= widths[column];
            return true;
        };
        const bool change = fits(changeColumn);
        const bool prior = change && fits(priorColumn);
        if ((currentColumn() == priorColumn && !prior) || (currentColumn() == changeColumn && !change))
            setCurrentCell(currentRow(), latestColumn);
        setColumnHidden(priorColumn, !prior);
        setColumnHidden(changeColumn, !change);
        horizontalHeaderItem(changeColumn)->setText(prior ? QStringLiteral("Change") : "Change vs\n" + iso(m_prior));

        // Once every full name fits, share the spare width so that the amounts stay near their names.
        const int amounts = 1 + change + prior;
        const int spare = std::max(0, rest - longest - padding) / (amounts + 1);
        for (int column : {priorColumn, latestColumn, changeColumn})
            if (!isColumnHidden(column)) setColumnWidth(column, widths[column] + spare);
        rest = std::max(rest - spare * amounts, padding);
        setColumnWidth(metricColumn, rest);
        for (int row = 0; row < rowCount(); ++row) {
            const auto& names = m_names[row];
            const auto name = std::find_if(names.cbegin(), names.cend(), [&](const QString& text) {
                return advance(font(), text) + padding <= rest;
            });
            item(row, metricColumn)->setText(name == names.cend() ? names.last() : *name);
        }
    }

    const QDate m_prior;
    const QDate m_latest;
    QList<QStringList> m_names;
};

// Fills the space the layout gives a scrolling table, less the part of a row
// that would be cut at the bottom. That remainder stays empty below the table.
class WholeRows final : public QWidget {
public:
    explicit WholeRows(QTableWidget* table) : m_table(table) {
        table->setParent(this);
        setSizePolicy(table->sizePolicy());
    }
    QSize sizeHint() const override { return m_table->sizeHint(); }
    QSize minimumSizeHint() const override { return m_table->minimumSizeHint(); }

protected:
    void resizeEvent(QResizeEvent*) override { fit(); }
    // The table has its header and border laid out only once it has been shown.
    void showEvent(QShowEvent*) override { fit(); }

private:
    void fit() {
        const auto* visibleRows = m_table->viewport();
        if (!m_table->isVisible() || visibleRows->height() == 0) m_table->setGeometry(rect());
        if (!m_table->isVisible()) return;
        // The header and border keep their height. A narrowing table can show its
        // horizontal bar until the columns have been laid out again, so leave that out.
        const auto* bar = m_table->horizontalScrollBar();
        const int around = m_table->height() - visibleRows->height() - (bar->isVisible() ? bar->height() : 0);
        const int room = height() - around, row = m_table->verticalHeader()->defaultSectionSize();
        const bool scrolls = m_table->verticalHeader()->length() > room;
        m_table->setGeometry(0, 0, width(), height() - (scrolls && room > row ? room % row : 0));
    }

    QTableWidget* m_table;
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
    for (const auto& line : report.lines)
        if (!line.series(m_cadence).isEmpty()) highlights << &line;
    std::stable_sort(highlights.begin(), highlights.end(),
                     [](const Line* a, const Line* b) { return rank(*a) < rank(*b); });
    for (const auto* line : highlights) table->add(*line, m_cadence);
    table->setCurrentCell(0, 0);
    layout->addWidget(new WholeRows(table), 1);
    auto* legend = new QLabel("USD · EPS USD/share · share counts · * derived");
    legend->setWordWrap(true);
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
