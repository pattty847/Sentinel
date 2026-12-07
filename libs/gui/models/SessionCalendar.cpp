#include "SessionCalendar.hpp"
#include <QDateTime>
#include <limits>

namespace {
QDate periodStart(QDate date, SessionCalendar::Unit unit) {
    if (unit == SessionCalendar::Unit::Week) return date.addDays(1 - date.dayOfWeek());
    if (unit == SessionCalendar::Unit::Month) return QDate(date.year(), date.month(), 1);
    return date;
}
QDate nextPeriod(QDate date, SessionCalendar::Unit unit) {
    if (unit == SessionCalendar::Unit::Month) return date.addMonths(1);
    return date.addDays(unit == SessionCalendar::Unit::Week ? 7 : 1);
}
QDateTime firstInstant(QDate date, const QTimeZone& zone) {
    // startOfDay handles a skipped midnight. Some zones skipped an entire date
    // (Apia, 2011-12-30); that date contributes no instants to its period.
    for (int skipped = 0; skipped < 3 && date.isValid(); ++skipped, date = date.addDays(1)) {
        auto start = date.startOfDay(zone);
        // Some backends choose the second midnight of a fold in startOfDay.
        // A period must include both occurrences (Havana, 2020-11-01).
        const QDateTime midnight(date, QTime(0, 0), zone, QDateTime::TransitionResolution::RelativeToBefore);
        if (midnight.isValid() && midnight.date() == date && (!start.isValid() || midnight < start)) start = midnight;
        if (start.isValid()) return start;
    }
    return {};
}
}

bool SessionCalendar::setZone(const QTimeZone& zone) {
    if (!zone.isValid()) return false;
    m_zone = zone;
    return true;
}

SessionCalendar::Range SessionCalendar::containing(qint64 ms, Unit unit) const {
    if (!m_zone.isValid()) return {};
    const auto date = QDateTime::fromMSecsSinceEpoch(ms, m_zone).date();
    if (!date.isValid()) return {};
    const auto startDate = periodStart(date, unit);
    const auto start = firstInstant(startDate, m_zone);
    const auto end = firstInstant(nextPeriod(startDate, unit), m_zone);
    if (!start.isValid() || !end.isValid()) return {};
    const Range range{start.toMSecsSinceEpoch(), end.toMSecsSinceEpoch()};
    return range.contains(ms) ? range : Range{};
}

std::array<SessionCalendar::Range, 3> SessionCalendar::neighbours(qint64 ms, Unit unit) const {
    const auto current = containing(ms, unit);
    if (!current.isValid()) return {};
    const auto previous = current.startMs == std::numeric_limits<qint64>::min()
        ? Range{} : containing(current.startMs - 1, unit);
    return {previous, current, containing(current.endMs, unit)};
}
