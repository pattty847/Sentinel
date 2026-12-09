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
qint64 at(QDate date, QTime time, const QTimeZone& zone) {
    // No boundary time falls in a DST gap or fold of its city (changes are at 01:00-02:00).
    return QDateTime(date, time, zone).toMSecsSinceEpoch();
}
}

SessionCalendar::Cities SessionCalendar::Cities::standard() {
    return {QTimeZone("America/New_York"), QTimeZone("Europe/London")};
}

bool SessionCalendar::setZone(const QTimeZone& zone) {
    if (!zone.isValid()) return false;
    m_zone = zone;
    return true;
}

SessionCalendar::TradingSession SessionCalendar::tradingSession(qint64 ms, const Cities& cities) {
    if (!cities.newYork.isValid() || !cities.london.isValid()) return {};
    // New York date D owns Asia [close(D-1), London open(D)), London [London open(D), open(D))
    // and New York [open(D), close(D)). London's 08:00 is 02:00-04:00 in New York, so the
    // three tile [close(D-1), close(D)) in order; the date of ms in New York or the next one owns it.
    const QDate nyDate = QDateTime::fromMSecsSinceEpoch(ms, cities.newYork).date();
    for (const QDate date : {nyDate, nyDate.addDays(1)}) {
        const qint64 asia = at(date.addDays(-1), QTime(17, 0), cities.newYork);
        const qint64 london = at(date, QTime(8, 0), cities.london);
        const qint64 open = at(date, QTime(9, 30), cities.newYork);
        const qint64 close = at(date, QTime(17, 0), cities.newYork);
        if (ms < asia || ms >= close) continue;
        if (ms < london) return {{asia, london}, Market::Asia};
        if (ms < open) return {{london, open}, Market::London};
        return {{open, close}, Market::NewYork};
    }
    return {};
}

const char* SessionCalendar::marketName(Market market) {
    return market == Market::Asia ? "Asia" : market == Market::London ? "London" : "New York";
}

const char* SessionCalendar::unitName(Unit unit) {
    switch (unit) {
    case Unit::Week: return "week";
    case Unit::Month: return "month";
    case Unit::Sessions: return "sessions";
    case Unit::Day: break;
    }
    return "day";
}

std::optional<SessionCalendar::Unit> SessionCalendar::unitFromName(const QString& name) {
    for (const auto unit : {Unit::Day, Unit::Week, Unit::Month, Unit::Sessions})
        if (name == QLatin1String(unitName(unit))) return unit;
    return std::nullopt;
}

SessionCalendar::Range SessionCalendar::containing(qint64 ms, Unit unit) const {
    if (unit == Unit::Sessions) {
        const auto session = tradingSession(ms, m_cities);
        return session.range.contains(ms) ? session.range : Range{};
    }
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

QString SessionCalendar::title(const Range& range, Unit unit) const {
    if (!range.isValid()) return {};
    if (unit == Unit::Sessions) {
        const auto session = tradingSession(range.startMs, m_cities);
        return session.range.isValid() ? QString::fromLatin1(marketName(session.market)) : QString();
    }
    if (!m_zone.isValid()) return {};
    // QDate::toString(format) uses the C locale: English names on every host.
    const QDate date = QDateTime::fromMSecsSinceEpoch(range.startMs, m_zone).date();
    if (unit == Unit::Week) return QStringLiteral("Week ") + date.toString(QStringLiteral("d MMM"));
    if (unit == Unit::Month) return date.toString(QStringLiteral("MMM yyyy"));
    return date.toString(QStringLiteral("ddd d MMM"));
}
