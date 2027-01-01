#include "SecStatementsDialog.hpp"
#include "SecStatementChart.hpp"
#include "SecUi.hpp"
#include "TableChrome.hpp"
#include <QButtonGroup>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLocale>
#include <QPainter>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QTableWidget>

namespace secFinancials {
namespace {
// Keep names and units fixed while navigating the statement. The selected
// metric stays highlighted even when a different control has keyboard focus.
class MetricHeader final : public QHeaderView {
public:
    explicit MetricHeader(QTableWidget* table) : QHeaderView(Qt::Vertical, table), m_table(table) {
        setSectionsClickable(true);
        viewport()->setCursor(Qt::PointingHandCursor);
        setFixedWidth(204);
        connect(table, &QTableWidget::currentCellChanged, this, [this] { viewport()->update(); });
    }

protected:
    void paintSection(QPainter* paint, const QRect& rect, int row) const override {
        const auto* item = m_table->verticalHeaderItem(row);
        if (!item) return;
        const bool active = row == m_table->currentRow();
        paint->save();
        paint->fillRect(rect, active ? theme::sel() : theme::raised());
        if (active) paint->fillRect(QRect(rect.left(), rect.top(), 3, rect.height()), theme::accent());
        paint->setPen(theme::divider());
        paint->drawLine(rect.bottomLeft(), rect.bottomRight());
        const auto unit = item->data(Qt::UserRole).toString();
        QFont font = m_table->font();
        font.setPixelSize(11);
        paint->setFont(font);
        paint->setPen(active ? theme::text2() : theme::text3());
        const auto bounds = rect.adjusted(10, 0, -8, -1);
        paint->drawText(bounds, Qt::AlignRight | Qt::AlignVCenter, unit);
        const int labelWidth = bounds.width() - paint->fontMetrics().horizontalAdvance(unit) - 8;
        font.setPixelSize(12);
        paint->setFont(font);
        paint->setPen(active ? theme::text() : theme::text2());
        paint->drawText(bounds, Qt::AlignLeft | Qt::AlignVCenter,
                        paint->fontMetrics().elidedText(item->text(), Qt::ElideRight, labelWidth));
        paint->restore();
    }
private:
    QTableWidget* m_table;
};

class AmountDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        // Let the theme draw the cell, but never let a style elide the scale
        // suffix or derived marker. The header reserves room at 11 px.
        QStyleOptionViewItem cell(option);
        initStyleOption(&cell, index);
        const auto number = cell.text;
        cell.text.clear();
        const auto* style = cell.widget ? cell.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);
        painter->save();
        const auto bounds = cell.rect.adjusted(4, 0, -4, 0);
        if (bounds.width() < 76 || cell.fontMetrics.horizontalAdvance(number) > bounds.width())
            cell.font.setPixelSize(11);
        painter->setFont(cell.font);
        painter->setPen(cell.state.testFlag(QStyle::State_Selected) ? theme::text() : cell.palette.color(QPalette::Text));
        painter->drawText(bounds, Qt::AlignRight | Qt::AlignVCenter, number);
        painter->restore();
    }
};

class ValueTable final : public QTableWidget {
public:
    explicit ValueTable(const QString& name) {
        setObjectName(name);
        setEditTriggers(QAbstractItemView::NoEditTriggers);
        setSelectionMode(QAbstractItemView::SingleSelection);
        setShowGrid(false);
        setWordWrap(false);
        setFrameShape(QFrame::NoFrame);
        tableChrome::apply(this);
        setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        horizontalHeader()->setDefaultAlignment(Qt::AlignRight | Qt::AlignVCenter);
        setStyleSheet(theme::themed(
            "QTableView {background:@surface; color:@text; border:none; selection-background-color:@sel;}"
            "QTableView::item {border:0px; border-bottom:1px solid @divider; padding:1px 2px;}"
            "QTableView::item:selected {color:@text; background:@sel; border:1px solid @selLine;}"));
    }
    QSize sizeHint() const override {
        auto size = QTableWidget::sizeHint();
        if (!verticalHeader()->isHidden()) size.setHeight(horizontalHeader()->height() + verticalHeader()->length() + 1);
        return size;
    }
    void keyPressEvent(QKeyEvent* event) override {
        if (event->matches(QKeySequence::Copy) && currentItem()) {
            const auto raw = currentItem()->data(Qt::UserRole);
            QApplication::clipboard()->setText(raw.isValid() ? raw.toString() : currentItem()->text());
            return;
        }
        QTableWidget::keyPressEvent(event);
    }
};

QLabel* textLabel(const QString& name, const QString& text = {}) {
    auto* label = new QLabel(text);
    label->setObjectName(name);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
    label->setStyleSheet(theme::themed("color:@text2;"));
    return label;
}

QPushButton* segment(const QString& label, const QString& name, QButtonGroup* group) {
    auto* button = secUi::action(label, name);
    button->setCheckable(true);
    button->setStyleSheet(button->styleSheet() + theme::themed(
        "QPushButton:checked {background:@sel; border-color:@selLine; color:@text;}"
        "QPushButton:checked:focus {border-color:@accent;}"));
    group->addButton(button);
    return button;
}

QString amount(double value) {
    return QString::number(value, 'f', QLocale::FloatingPointShortest);
}

QString cellText(QString text) {
    return text.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ');
}

QString evidenceFor(const Line& line, const QJsonObject& point, Cadence cadence) {
    const auto end = point["periodEnd"].toString();
    const auto start = point["periodStart"].toString();
    const auto availability = point["availableAt"].toString();
    QStringList text;
    if (!end.isEmpty()) {
        text << (start == end ? "Balance date  " + end : "Period  " + start + "  to  " + end)
             << "Available  " + availability;
        if (point["derived"].toBool()) text << "Derived  " + point["derivation"].toString();
        else text << "Reported";
        if (const auto scope = valueScope(point); !scope.isEmpty()) text << scope;
        const auto inputs = strings(point["inputMetrics"]);
        const auto evidence = strings(point["evidenceMetrics"]);
        if (!inputs.isEmpty()) text << "Inputs  " + inputs.join(", ").replace('_', ' ');
        if (!evidence.isEmpty() && evidence != inputs) text << "Evidence  " + evidence.join(", ").replace('_', ' ');
        for (const auto& warning : strings(point["qualityFlags"])) text << "• " + QString(warning).replace('_', ' ');
        text << "";
        for (const auto& entry : point["sources"].toArray()) {
            const auto s = entry.toObject();
            if (s == point["availabilitySource"].toObject() && s != point["selectedSource"].toObject())
                text << "First available";
            if (s == point["selectedSource"].toObject()) text << "Selected evidence";
            text << QString("%1   %2   %3   %4.%5").arg(s["form"].toString(), s["filed"].toString(),
                s["accessionNumber"].toString(), s["taxonomy"].toString(), s["concept"].toString());
            if (!s["sourceUrl"].toString().isEmpty()) text << s["sourceUrl"].toString();
            if (const auto scope = sourceScope(s); !scope.isEmpty()) text << scope;
        }
    } else {
        text << "No observation is available for this period.";
    }
    text.append(line.warnings(cadence));
    return text.join('\n');
}

QString origin(const QJsonObject& point) {
    if (point.isEmpty()) return "Unavailable";
    return point["derived"].toBool() ? "Derived" : "Reported";
}
}

QTableWidget* latestValues(const Report& report, bool compactLayout) {
    auto* table = new ValueTable(compactLayout ? "secLatestCompact" : "secLatestValues");
    table->setAccessibleName("Latest observations by metric");
    table->verticalHeader()->hide();
    table->setColumnCount(compactLayout ? 3 : 5);
    table->setHorizontalHeaderLabels({"Metric", "Value", "Period end", "Unit", "Form"});
    table->horizontalHeaderItem(0)->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->setRowCount(report.latest.size());
    for (int row = 0; row < report.latest.size(); ++row) {
        const auto& obs = report.latest[row];
        const QStringList cells{obs.name, obs.value.isEmpty() ? QStringLiteral("—") : obs.value,
            obs.date.isValid() ? obs.date.toString(Qt::ISODate) : QStringLiteral("—"), unitName(obs.unit),
            obs.form.isEmpty() ? QStringLiteral("—") : obs.form};
        for (int column = 0; column < table->columnCount(); ++column) {
            auto* item = new QTableWidgetItem(cells[column]);
            item->setToolTip(cells.join("  ·  "));
            if (column) item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            table->setItem(row, column, item);
        }
    }
    if (!compactLayout) {
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        table->verticalHeader()->setMaximumSectionSize(34);
        table->verticalHeader()->setDefaultSectionSize(31);
    }
    return table;
}

StatementsDialog::StatementsDialog(const Report& report, QWidget* parent) : QDialog(parent), m_report(report) {
    setObjectName("secStatements");
    setWindowTitle(report.ticker + " · Financial statements");
    setMinimumSize(806, 550);
    resize(1070, 695);
    setStyleSheet(theme::themed("QDialog#secStatements {background:@surface;}"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 13, 16, 11);
    layout->setSpacing(9);
    buildNavigation(layout);

    auto* heading = new QHBoxLayout;
    m_title = textLabel("statementMetric");
    m_title->setStyleSheet(theme::themed("color:@text; font-weight:600; font-size:17px;"));
    heading->addWidget(m_title, 1);
    m_help = textLabel("statementRowHelp", "Select a row to chart it");
    m_help->setStyleSheet(theme::themed("color:@text3;"));
    heading->addWidget(m_help);
    m_sources = secUi::action("Sources", "statementSources");
    m_sources->setCheckable(true);
    heading->addWidget(m_sources);
    layout->addLayout(heading);
    m_exact = textLabel("statementExact");
    m_exact->setWordWrap(true);
    layout->addWidget(m_exact);

    m_table = new ValueTable("statementTable");
    m_table->setItemDelegate(new AmountDelegate(m_table));
    m_table->setAccessibleName("Select a financial metric and period");
    m_table->setVerticalHeader(new MetricHeader(m_table));
    m_table->verticalHeader()->setMaximumSectionSize(35);
    m_table->verticalHeader()->setDefaultSectionSize(28);
    m_table->horizontalHeader()->setFixedHeight(37);
    m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignCenter);
    m_chart = new StatementChart(m_table);
    layout->addWidget(m_chart, 4);
    m_evidence = new QPlainTextEdit;
    m_evidence->setReadOnly(true);
    m_evidence->setObjectName("statementEvidence");
    m_evidence->setAccessibleName("Filing sources and calculation");
    m_evidence->setStyleSheet(theme::themed("color:@text; background:@raised; border:1px solid @line; padding:7px;"));
    m_evidence->hide();
    layout->addWidget(m_evidence, 4);
    layout->addWidget(m_table);
    m_latestNote = textLabel("latestNote", "Latest observations by date. The SEC summary can omit units and cover different periods.");
    m_latestNote->setWordWrap(true);
    layout->addWidget(m_latestNote);
    m_latest = latestValues(report, false);
    layout->addWidget(m_latest, 1);
    m_footnote = textLabel("statementLegend");
    m_footnote->setStyleSheet(theme::themed("color:@text3; font-size:11px;"));
    m_footnote->setWordWrap(true);
    layout->addWidget(m_footnote);
    connect(m_sources, &QPushButton::toggled, this, &StatementsDialog::showSources);
    connect(m_table, &QTableWidget::currentCellChanged, this, &StatementsDialog::updateSelection);
    connect(m_table->verticalHeader(), &QHeaderView::sectionClicked, this, [this](int row) {
        m_table->setCurrentCell(row, std::max(0, m_table->currentColumn()));
    });
    connect(m_table, &QTableWidget::cellActivated, this, [this] { m_sources->toggle(); });
    connect(m_copy, &QPushButton::clicked, this, &StatementsDialog::copyTable);
}

void StatementsDialog::buildNavigation(QVBoxLayout* layout) {
    auto* top = new QHBoxLayout;
    auto* name = textLabel("statementCompany", m_report.ticker + "   " + m_report.company);
    name->setStyleSheet(theme::themed("color:@text; font-weight:600; font-size:15px;"));
    name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    name->setToolTip(name->text());
    top->addWidget(name, 1);
    auto* periods = new QButtonGroup(this);
    m_annual = segment("Annual", "statementAnnual", periods);
    m_quarterly = segment("Quarterly", "statementQuarterly", periods);
    top->addWidget(m_annual);
    top->addWidget(m_quarterly);
    layout->addLayout(top);
    auto* tabs = new QHBoxLayout;
    auto* groups = new QButtonGroup(this);
    auto tab = [&](const QString& id, const QString& label) {
        auto* button = segment(label, "statementTab_" + id, groups);
        m_tabs.insert(id, button);
        tabs->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, id] { showGroup(id); });
    };
    tab("income", "Income");
    tab("balance", "Balance sheet");
    tab("cash", "Cash flow");
    tab("latest", "Latest values");
    m_tabs["latest"]->setEnabled(!m_report.latest.isEmpty());
    for (const auto& id : {"income", "balance", "cash"})
        m_tabs[id]->setEnabled(!m_report.ends(id, Cadence::Annual).isEmpty()
                            || !m_report.ends(id, Cadence::Quarterly).isEmpty());
    tabs->addStretch();
    m_copy = secUi::action("Copy table", "statementCopy");
    tabs->addWidget(m_copy);
    layout->addLayout(tabs);
    connect(periods, &QButtonGroup::buttonClicked, this, [this](QAbstractButton* choice) {
        const auto cadence = choice == m_annual ? Cadence::Annual : Cadence::Quarterly;
        if (cadence == m_cadence) return;
        m_cadence = cadence;
        const auto* line = m_lines.value(m_table->currentRow());
        rebuild(line ? line->metric : QString{}, {});
    });
}

void StatementsDialog::showMetric(const QString& metric, Cadence cadence) {
    m_cadence = cadence;
    const auto it = std::find_if(m_report.lines.cbegin(), m_report.lines.cend(),
                                 [&](const auto& line) { return line.metric == metric; });
    showGroup(it == m_report.lines.cend() ? "latest" : it->group, metric);
    show();
    raise();
    activateWindow();
}

void StatementsDialog::showGroup(const QString& group, const QString& metric) {
    const bool latest = group == "latest";
    m_group = group;
    m_tabs[group]->setChecked(true);
    m_sources->setChecked(false);
    for (QWidget* widget : QList<QWidget*>{m_title, m_sources, m_exact, m_chart, m_table, m_annual, m_quarterly, m_help})
        widget->setVisible(!latest);
    m_latest->setVisible(latest);
    m_latestNote->setVisible(latest);
    if (latest) {
        m_footnote->setText("SEC Company Facts · Individual observations from the provider summary · — unavailable");
        if (m_latest->currentRow() < 0) m_latest->setCurrentCell(0, 1);
        m_latest->setFocus();
        return;
    }
    const bool annual = !m_report.ends(group, Cadence::Annual).isEmpty();
    const bool quarterly = !m_report.ends(group, Cadence::Quarterly).isEmpty();
    m_annual->setEnabled(annual);
    m_quarterly->setEnabled(quarterly);
    if (!annual) m_cadence = Cadence::Quarterly;
    if (!quarterly) m_cadence = Cadence::Annual;
    (m_cadence == Cadence::Annual ? m_annual : m_quarterly)->setChecked(true);
    m_footnote->setText("SEC Company Facts  ·  * derived  ·  — unavailable  ·  K thousands, M millions, B billions, T trillions");
    rebuild(metric, m_dates.value(m_table->currentColumn()));
}

void StatementsDialog::rebuild(const QString& metric, QDate preferred) {
    const QSignalBlocker block(m_table);
    m_lines.clear();
    m_dates = m_report.ends(m_group, m_cadence);
    for (const auto& line : m_report.lines)
        if (line.group == m_group && !line.series(m_cadence).isEmpty()) m_lines << &line;
    m_table->clear();
    m_table->setRowCount(m_lines.size());
    m_table->setColumnCount(m_dates.size());
    int selected = 0;
    auto smallFont = m_table->font();
    smallFont.setPixelSize(11);
    const QFontMetrics numberMetrics(smallFont);
    int minimumWidth = 66;
    for (int column = 0; column < m_dates.size(); ++column) {
        const auto date = m_dates[column];
        auto* header = new QTableWidgetItem(date.toString("MMM dd\nyyyy"));
        header->setToolTip(date.toString(Qt::ISODate));
        m_table->setHorizontalHeaderItem(column, header);
    }
    for (int row = 0; row < m_lines.size(); ++row) {
        const auto* line = m_lines[row];
        if (line->metric == metric) selected = row;
        auto* header = new QTableWidgetItem(line->label);
        header->setToolTip(line->label + " · " + unitName(line->unit));
        header->setData(Qt::UserRole, unitName(line->unit));
        header->setData(Qt::AccessibleTextRole, header->toolTip());
        m_table->setVerticalHeaderItem(row, header);
        for (int column = 0; column < m_dates.size(); ++column) {
            const auto date = m_dates[column];
            const auto point = line->series(m_cadence).value(date);
            const auto number = point["value"].toDouble();
            const bool derived = point["derived"].toBool();
            auto* item = new QTableWidgetItem(point.isEmpty() ? "—" : compact(number) + (derived ? "*" : ""));
            minimumWidth = std::max(minimumWidth, numberMetrics.horizontalAdvance(item->text()) + 9);
            item->setData(Qt::UserRole, point.isEmpty() ? "—" : amount(number));
            item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            const auto display = point.isEmpty() ? QStringLiteral("—") : exact(number) + " " + unitName(line->unit);
            auto description = QString("%1 · %2 · %3 · %4").arg(line->label, date.toString(Qt::ISODate), display, origin(point));
            if (const auto scope = valueScope(point); !scope.isEmpty()) description += " · " + scope;
            item->setToolTip(description);
            item->setData(Qt::AccessibleTextRole, description);
            if (point.isEmpty()) item->setForeground(theme::text3());
            else if (number < 0) item->setForeground(theme::negative().lighter(120));
            m_table->setItem(row, column, item);
        }
    }
    m_table->horizontalHeader()->setMinimumSectionSize(minimumWidth);
    const int column = m_dates.contains(preferred) ? int(m_dates.indexOf(preferred)) : int(m_dates.size()) - 1;
    m_table->setCurrentCell(selected, column);
    updateSelection(selected, column, -1, -1);
    fitRows();
    m_table->setFocus();
}

void StatementsDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    fitRows();
}

void StatementsDialog::fitRows() {
    if (m_lines.isEmpty() || m_group == "latest") return;
    // Give leftover space to the chart instead of showing a partial row.
    const int header = m_table->horizontalHeader()->height();
    const int row = m_table->verticalHeader()->defaultSectionSize();
    const int count = m_table->rowCount();
    m_table->setMinimumHeight(header + row * std::min(count, 4));
    // The layout's minimum counts one line of the readout. A long one wraps to a second in a narrow window.
    const int reserved = layout()->minimumSize().height() - m_table->minimumHeight()
        + m_exact->fontMetrics().lineSpacing();
    const int fit = std::max(4, (height() - reserved - header) / row);
    m_table->setMaximumHeight(header + row * std::min(count, fit));
}

void StatementsDialog::updateSelection(int row, int column, int oldRow, int) {
    if (row < 0 || row >= m_lines.size() || column < 0 || column >= m_dates.size()) return;
    if (row != oldRow) {
        for (int index : {oldRow, row}) {
            if (index < 0 || index >= m_table->rowCount()) continue;
            for (int i = 0; i < m_table->columnCount(); ++i)
                m_table->item(index, i)->setBackground(index == row ? theme::bg1() : theme::surface());
        }
        m_chart->setLine(*m_lines[row], m_cadence, m_dates);
    }
    m_chart->setColumn(column);
    updateDetail(row, column);
}

void StatementsDialog::updateDetail(int row, int column) {
    const auto& line = *m_lines[row];
    const auto date = m_dates[column];
    const auto point = line.series(m_cadence).value(date);
    m_title->setText(line.label + "   ·   " + unitName(line.unit));
    const auto number = point.isEmpty() ? QStringLiteral("—") : exact(point["value"].toDouble()) + " " + unitName(line.unit);
    QString text = date.toString(Qt::ISODate) + "   ·   " + number + "   ·   " + origin(point);
    if (!point.isEmpty()) text += "   ·   Available " + point["availableAt"].toString();
    if (const auto scope = valueScope(point); !scope.isEmpty()) text += "   ·   " + scope;
    if (!strings(point["qualityFlags"]).isEmpty() || !line.warnings(m_cadence).isEmpty()) text += "   ·   See notes";
    m_exact->setText(text);
    m_evidence->setPlainText(evidenceFor(line, point, m_cadence));
}

void StatementsDialog::showSources(bool visible) {
    m_help->setText(visible ? "Select a row for its sources" : "Select a row to chart it");
    m_sources->setText(visible ? "Back to chart" : "Sources");
    m_chart->setVisible(!visible);
    m_evidence->setVisible(visible);
    fitRows();
}

void StatementsDialog::copyTable() {
    const bool latest = m_group == "latest";
    auto* table = latest ? m_latest : m_table;
    QStringList header;
    if (!latest) header << "Metric" << "Unit";
    for (int column = 0; column < table->columnCount(); ++column)
        header << (latest ? table->horizontalHeaderItem(column)->text() : m_dates[column].toString(Qt::ISODate));
    QString title = m_report.ticker + '\t' + m_tabs[m_group]->text();
    if (!latest) title += '\t' + (m_cadence == Cadence::Annual ? m_annual : m_quarterly)->text();
    QStringList lines{title, header.join('\t')};
    for (int row = 0; row < table->rowCount(); ++row) {
        QStringList values;
        if (!latest) values << m_lines[row]->label << m_lines[row]->unit;
        for (int column = 0; column < table->columnCount(); ++column) {
            const auto* item = table->item(row, column);
            values << cellText(latest ? item->text() : item->data(Qt::UserRole).toString());
        }
        lines << values.join('\t');
    }
    if (!latest) {
        lines << "" << "Metric\tPeriod end\tSource\tAvailable";
        for (const auto* line : m_lines)
            for (auto date : m_dates) {
                const auto point = line->series(m_cadence).value(date);
                if (!point.isEmpty())
                    lines << QStringList{line->label, date.toString(Qt::ISODate), origin(point),
                                         point["availableAt"].toString()}.join('\t');
            }
    }
    QApplication::clipboard()->setText(lines.join('\n'));
    m_copy->setText("Copied");
    QTimer::singleShot(1500, m_copy, [this] { m_copy->setText("Copy table"); });
}
} // namespace secFinancials
