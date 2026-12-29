#pragma once

#include <QStringList>

// Public names accepted by both the settings dialog and the two screenshot routes.
// Keep matching exact so an invalid target cannot fall through to another page.
namespace chartsettings {
inline const QStringList &sections() {
    static const QStringList names{"Chart", "Candles", "Volume", "Heatmap", "Footprint",
                                   "Order Flow", "Trades", "TPO", "Tick", "Advanced"};
    return names;
}

inline QString sectionName(const QString &name) {
    if (name == "Look") return QStringLiteral("Heatmap");
    if (name == "Live") return QStringLiteral("Tick");
    if (name == "Budgets" || name == "Debug") return QStringLiteral("Advanced");
    return sections().contains(name) ? name : QString{};
}

inline bool isSectionTarget(const QString &target) {
    return target.startsWith("settings:") && !sectionName(target.mid(9)).isEmpty();
}
} // namespace chartsettings
