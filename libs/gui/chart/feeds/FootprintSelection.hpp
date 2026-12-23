#pragma once
#include "chart/core/FootprintGrouping.hpp"
#include <QString>

namespace chart {
// A menu opened on one selection must not operate on a later one, even after
// switching away and back to the same symbol, timeframe and price increment.
struct FootprintSelection {
    QString symbol;
    int64_t timeframeMs = 0;
    uint64_t generation = 0;
    FootprintGrouping rows;

    bool matches(const FootprintSelection& shown) const {
        return generation == shown.generation && symbol == shown.symbol && timeframeMs == shown.timeframeMs &&
            rows.fixed == shown.rows.fixed && rows.step == shown.rows.step;
    }

    QString reason() const {
        using Issue = FootprintRowIssue;
        switch (rows.issue) {
        case Issue::None: return {};
        case Issue::Hidden: return QStringLiteral("Footprint is hidden");
        case Issue::Unsupported: return QStringLiteral("Use a timeframe of 1 second or more");
        case Issue::Loading: return QStringLiteral("Waiting for visible rows");
        case Issue::Unavailable: return QStringLiteral("Trade data unavailable");
        case Issue::Incomplete: return QStringLiteral("Incomplete trade data");
        case Issue::Empty: return QStringLiteral("No trade data in view");
        case Issue::Outside: return QStringLiteral("No rows in this price range");
        case Issue::Invalid: return QStringLiteral("Invalid trade data");
        case Issue::Mixed: return QStringLiteral("Visible rows have different sizes");
        case Issue::Incompatible: return QStringLiteral("Rows do not align. Unlock rows");
        case Issue::Capacity: return QStringLiteral("Too many rows. Zoom in or unlock rows");
        }
        return {};
    }
};
} // namespace chart
