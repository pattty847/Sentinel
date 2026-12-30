#include "chart/core/WeekdayAxis.hpp"
#include <QDateTime>
#include <QTimeZone>
#include <memory>

namespace chart {
namespace {
// The rules the conversions rely on: standard or daylight time, changed on a Sunday.
bool usable(qint64 atMs, int offsetSeconds) {
    if (offsetSeconds != -18000 && offsetSeconds != -14400) return false;
    return atMs == WeekdayAxis::kFirstMs ||
           QDateTime::fromMSecsSinceEpoch(atMs, QTimeZone::UTC).addSecs(offsetSeconds).date().dayOfWeek() == Qt::Sunday;
}

std::unique_ptr<const WeekdayAxis> build() {
    const QTimeZone zone("America/New_York");
    if (!zone.isValid() || !zone.hasTransitions()) return {};
    QDateTime at = QDateTime::fromMSecsSinceEpoch(WeekdayAxis::kFirstMs, QTimeZone::UTC);
    std::vector<WeekdayAxis::Offset> offsets;
    const auto add = [&offsets](qint64 ms, int seconds) {
        if (!offsets.empty() && offsets.back().offsetMs == seconds * 1000.0) return true; // a relabel keeps the offset
        if (!usable(ms, seconds)) return false;
        offsets.push_back({double(ms), seconds * 1000.0});
        return true;
    };
    if (!add(WeekdayAxis::kFirstMs, zone.offsetFromUtc(at))) return {};
    for (auto next = zone.nextTransition(at); next.atUtc.isValid(); next = zone.nextTransition(at)) {
        const qint64 ms = next.atUtc.toMSecsSinceEpoch();
        if (ms >= WeekdayAxis::kLastMs || next.atUtc <= at) break;
        if (!add(ms, next.offsetFromUtc)) return {};
        at = next.atUtc;
    }
    return std::make_unique<const WeekdayAxis>(std::move(offsets));
}
} // namespace

const WeekdayAxis* WeekdayAxis::newYork() {
    static const std::unique_ptr<const WeekdayAxis> axis = build();
    return axis.get();
}
} // namespace chart
