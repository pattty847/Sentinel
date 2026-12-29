#pragma once

#include "SecFinancialData.hpp"
#include <QWidget>

namespace secFinancials {
class StatementsDialog;

class Overview final : public QWidget {
public:
    explicit Overview(const Report& report);

private:
    void compare(const QString& metric);

    const Report m_report;
    const Cadence m_cadence;
    StatementsDialog* m_dialog = nullptr;
};
} // namespace secFinancials
