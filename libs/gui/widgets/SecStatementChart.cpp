#include "SecStatementChart.hpp"
#include "../themes/ThemePalette.hpp"
#include <QHeaderView>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QTableWidget>
#include <algorithm>
#include <cmath>

namespace secFinancials {
namespace {
// Rounded ticks without changing the zero baseline or rescaling individual bars.
double tickInterval(double span) {
    const double rough = span / 4;
    const double power = std::pow(10., std::floor(std::log10(rough)));
    if (power <= 0 || !std::isfinite(power)) return 0;
    for (double step : {1., 1.5, 2., 2.5, 3., 4., 5., 7.5, 10.})
        if (step * power >= rough * 0.91) return step * power;
    return 10 * power;
}
}

StatementChart::StatementChart(QTableWidget* table) : m_table(table) {
    if (!table) {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        return;
    }
    setObjectName("statementChart");
    setMinimumHeight(145);
    setMouseTracking(true);
    setFocusProxy(table);
    connect(table->horizontalHeader(), &QHeaderView::sectionResized, this, [this] { update(); });
    connect(table->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { update(); });
}

void StatementChart::setLine(const Line& line, Cadence cadence, const QList<QDate>& dates) {
    m_values.clear();
    const auto& series = line.series(cadence);
    for (auto date : dates) {
        const auto point = series.constFind(date);
        if (point == series.constEnd()) m_values.append(std::nullopt);
        else m_values.append(point->value("value").toDouble());
    }
    m_unit = unitName(line.unit);
    setAccessibleName(QString("%1 in %2 by period end").arg(line.label, m_unit));
    update();
}

void StatementChart::setColumn(int column) {
    m_column = column;
    update();
}

int StatementChart::columnLeft(int index) const {
    if (!m_table) return int(index * width() / std::max(1, int(m_values.size())));
    return m_table->viewport()->x() + m_table->columnViewportPosition(index);
}

void StatementChart::selectAt(int position) {
    if (!m_table || m_table->currentRow() < 0) return;
    const auto column = m_table->columnAt(position - m_table->viewport()->x());
    if (column >= 0 && column != m_column) m_table->setCurrentCell(m_table->currentRow(), column);
}

void StatementChart::mouseMoveEvent(QMouseEvent* event) { selectAt(event->position().x()); }
void StatementChart::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) return;
    selectAt(event->position().x());
    if (m_table) m_table->setFocus();
}

void StatementChart::paintEvent(QPaintEvent*) {
    QPainter paint(this);
    const bool large = m_table != nullptr;
    if (large) paint.fillRect(rect(), theme::raised());
    if (m_values.isEmpty()) return;
    double low = 0, high = 0;
    for (auto value : m_values) {
        if (!value) continue;
        low = std::min(low, *value);
        high = std::max(high, *value);
    }
    const bool flat = high == low;
    if (flat) { high = 1; low = -1; }
    const auto tick = large && !flat ? tickInterval(high - low) : 0.;
    if (tick > 0) {
        high = std::ceil(high / tick) * tick;
        low = std::floor(low / tick) * tick;
    }
    const int margin = large ? paint.fontMetrics().height() + 10 : 3;
    const int extent = std::max(1, height() - margin * 2);
    const auto y = [&](double value) {
        return margin + int(std::round((high - value) / (high - low) * extent));
    };
    const int zero = y(0);
    if (large) {
        const int left = m_table->viewport()->x();
        if (m_column >= 0) {
            QColor band = theme::sel();
            band.setAlpha(92);
            paint.fillRect(QRect(columnLeft(m_column), 0, m_table->columnWidth(m_column), height()), band);
        }
        paint.setPen(theme::text3());
        paint.drawText(QRect(10, 5, left - 20, 24), Qt::AlignLeft | Qt::AlignVCenter, m_unit);
        paint.setFont(m_table->horizontalHeader()->font());
        const int ticks = tick > 0 ? int(std::round((high - low) / tick)) : 0;
        for (int index = 0; ticks && index <= ticks; ++index) {
            const double amount = high - tick * index;
            const int at = y(amount);
            if (std::abs(at - zero) < 17) continue;
            paint.setPen(theme::divider());
            paint.drawLine(left, at, width() - 7, at);
            paint.setPen(theme::text3());
            paint.drawText(QRect(6, at - 10, left - 17, 20), Qt::AlignVCenter | Qt::AlignRight, compact(amount));
        }
        paint.setPen(theme::text2());
        paint.drawText(QRect(6, zero - 10, left - 17, 20), Qt::AlignVCenter | Qt::AlignRight, "0");
        paint.setClipRect(QRect(left, 0, m_table->viewport()->width(), height()));
    }
    paint.setPen(large ? theme::popupLine() : theme::line());
    paint.drawLine(0, zero, width(), zero);
    for (int index = 0; index < m_values.size(); ++index) {
        const int left = columnLeft(index);
        const int slot = large ? m_table->columnWidth(index) : columnLeft(index + 1) - left;
        const int size = large ? std::clamp(slot * 54 / 100, 3, 76) : std::max(1, slot * 3 / 4);
        const int x = left + (slot - size) / 2;
        const auto value = m_values[index];
        if (!value) {
            paint.setPen(theme::text3());
            if (large) paint.drawText(QRect(left, zero - 22, slot, 19), Qt::AlignCenter, "No data");
            else paint.drawLine(x + size / 3, height() / 2, x + 2 * size / 3, height() / 2);
            continue;
        }
        const bool selected = index == m_column;
        const int yValue = y(*value);
        const int magnitude = std::abs(yValue - zero);
        QColor ink = *value < 0 ? theme::negative() : theme::accent();
        ink.setAlpha(!large || selected ? 245 : 154);
        if (*value == 0) {
            paint.fillRect(QRect(x, zero - 1, size, 2), theme::text2());
        } else {
            const int bar = std::max(1, magnitude);
            paint.fillRect(QRect(x, *value < 0 ? zero + 1 : zero - bar, size, bar), ink);
        }
        if (!large) continue;
        const int top = *value < 0 ? yValue + 4 : yValue - 22;
        paint.setPen(selected ? theme::text() : theme::text2());
        paint.drawText(QRect(left, top, slot, 19), Qt::AlignCenter, compact(*value));
    }
}
} // namespace secFinancials
