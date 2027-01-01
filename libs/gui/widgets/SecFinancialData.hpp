#pragma once

#include <QDateTime>
#include <QJsonObject>
#include <QMap>
#include <optional>

namespace secFinancials {
enum class Cadence { Annual, Quarterly };

// Values share dates within a statement, never a unit or a numerical scale.
// Preserve every selected observation's original evidence for inspection.
struct Line {
    QString metric;
    QString label;
    QString group;
    QString unit;
    QMap<QDate, QJsonObject> annual;
    QMap<QDate, QJsonObject> quarterly;
    QStringList annualWarnings;
    QStringList quarterlyWarnings;

    const QMap<QDate, QJsonObject>& series(Cadence cadence) const {
        return cadence == Cadence::Annual ? annual : quarterly;
    }
    QStringList warnings(Cadence cadence) const {
        return cadence == Cadence::Annual ? annualWarnings : quarterlyWarnings;
    }
};

// The legacy summary can contain additional metrics without an explicit unit.
// Its period labels describe filing context and cannot be used for comparisons.
struct Latest {
    QString name;
    QString value;
    QString unit;
    QString form;
    QDate date;
};

struct Report {
    QString ticker;
    QString company;
    QDateTime assembled;
    QList<Line> lines;
    QList<Latest> latest;

    QList<QDate> ends(const QString& group, Cadence cadence) const;
};

std::optional<Report> decode(const QJsonObject& payload, QString& error);
QString compact(double value);
QString exact(double value);
QString unitName(const QString& unit);
QStringList strings(const QJsonValue& values);

// Plain words for an R&D source, or a value's sources, that leave out acquired in-process cost.
QString sourceScope(const QJsonObject& source);
QString valueScope(const QJsonObject& point);
} // namespace secFinancials
