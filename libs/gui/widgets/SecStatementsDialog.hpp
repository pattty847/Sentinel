#pragma once

#include "SecFinancialData.hpp"
#include <QDialog>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;
class QVBoxLayout;

namespace secFinancials {
class StatementChart;

class StatementsDialog final : public QDialog {
public:
    StatementsDialog(const Report& report, QWidget* parent);
    void showMetric(const QString& metric, Cadence cadence);

private:
    void resizeEvent(QResizeEvent* event) override;
    void fitRows();
    void buildNavigation(QVBoxLayout* layout);
    void showGroup(const QString& group, const QString& metric = {});
    void rebuild(const QString& metric, QDate preferred);
    void updateDetail(int row, int column);
    void copyTable();
    void showSources(bool visible);
    void updateSelection(int row, int column, int oldRow, int oldColumn);

    const Report m_report;
    QList<const Line*> m_lines;
    QList<QDate> m_dates;
    QString m_group;
    Cadence m_cadence = Cadence::Annual;
    QMap<QString, QPushButton*> m_tabs;
    QPushButton* m_annual;
    QPushButton* m_quarterly;
    QPushButton* m_copy;
    QLabel* m_title;
    QLabel* m_help;
    QLabel* m_exact;
    QPushButton* m_sources;
    QLabel* m_footnote;
    QLabel* m_latestNote;
    QTableWidget* m_table;
    QTableWidget* m_latest;
    StatementChart* m_chart;
    QPlainTextEdit* m_evidence;
};

QTableWidget* latestValues(const Report& report, bool compactLayout);
} // namespace secFinancials
