#pragma once

#include "SecFinancialData.hpp"
#include <QWidget>

class QTableWidget;

namespace secFinancials {
// One statement row per chart. The table is also the accessible keyboard
// control and defines the period-column geometry. A null table is a sparkline.
class StatementChart final : public QWidget {
public:
    explicit StatementChart(QTableWidget* table = nullptr);
    void setLine(const Line& line, Cadence cadence, const QList<QDate>& dates);
    void setColumn(int column);

protected:
    void paintEvent(QPaintEvent*) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    int columnLeft(int index) const;
    void selectAt(int position);
    QTableWidget* m_table;
    QList<std::optional<double>> m_values;
    QString m_unit;
    int m_column = -1;
};
} // namespace secFinancials
