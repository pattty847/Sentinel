#pragma once
// Calendar sessions in an explicitly supplied zone. No clock, QObject, settings or
// server session definitions: callers keep UTC epoch milliseconds at the boundary.
#include <QTimeZone>
#include <array>
#include <utility>

class SessionCalendar {
public:
    enum class Unit { Day, Week, Month }; // weeks start on Monday
    struct Range {
        qint64 startMs = 0, endMs = 0; // [startMs, endMs)
        bool isValid() const { return startMs < endMs; }
        bool contains(qint64 ms) const { return startMs <= ms && ms < endMs; }
        bool operator==(const Range&) const = default;
    };
    explicit SessionCalendar(QTimeZone zone) : m_zone(std::move(zone)) {}
    const QTimeZone& zone() const { return m_zone; }
    bool setZone(const QTimeZone& zone);
    // Invalid zones or unrepresentable dates return an invalid range.
    Range containing(qint64 ms, Unit unit) const;
    // Previous, containing, next; no assumption that days have 24 hours.
    std::array<Range, 3> neighbours(qint64 ms, Unit unit) const;
private:
    QTimeZone m_zone;
};
