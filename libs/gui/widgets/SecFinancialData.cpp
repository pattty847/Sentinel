#include "SecFinancialData.hpp"
#include <QJsonArray>
#include <QLocale>
#include <QSet>
#include <algorithm>
#include <cmath>

namespace secFinancials {
namespace {
constexpr int annualLimit = 6;
constexpr int quarterlyLimit = 8;

QDate dateOf(const QJsonValue& value) {
    return QDate::fromString(value.toString(), Qt::ISODate);
}

bool readHistory(const QJsonValue& history, QMap<QDate, QJsonObject>& points, int limit, const QString& unit) {
    if (!history.isArray() || history.toArray().size() > limit) return false;
    for (const auto& entry : history.toArray()) {
        const auto point = entry.toObject();
        const QDate start = dateOf(point["periodStart"]), end = dateOf(point["periodEnd"]);
        const QDate available = dateOf(point["availableAt"]);
        if (!start.isValid() || !end.isValid() || start > end || !available.isValid() || points.contains(end)
            || !point["value"].isDouble() || !std::isfinite(point["value"].toDouble())
            || point["unit"].toString() != unit || !point["reported"].isBool() || !point["derived"].isBool()
            || point["reported"].toBool() == point["derived"].toBool()
            || point["sources"].toArray().isEmpty()) return false;
        points.insert(end, point);
    }
    return true;
}

Latest latest(const QString& key, const QJsonValue& value) {
    Latest result;
    result.name = key;
    result.name.replace('_', ' ');
    if (!result.name.isEmpty()) result.name[0] = result.name[0].toUpper();
    if (key == "eps") result.name = "Basic EPS";
    auto selected = value.toObject();
    if (selected.contains("annual") || selected.contains("quarterly")) {
        const auto series = selected;
        selected = {};
        for (const auto& cadence : {QStringLiteral("quarterly"), QStringLiteral("annual")}) {
            for (const auto& entry : series.value(cadence).toArray()) {
                const auto candidate = entry.toObject();
                const auto date = dateOf(candidate["date"]);
                if (!date.isValid() || (result.date.isValid() && date <= result.date)) continue;
                selected = candidate;
                result.date = date;
            }
        }
    } else {
        result.date = dateOf(selected["date"]);
    }
    const auto number = value.isObject() ? selected.value("value") : value;
    if (number.isDouble()) result.value = QString::number(number.toDouble(), 'g', QLocale::FloatingPointShortest);
    else if (number.isString()) result.value = number.toString();
    result.unit = selected["unit"].toString();
    result.form = selected["form"].toString();
    return result;
}
}

QStringList strings(const QJsonValue& values) {
    QStringList result;
    for (const auto& entry : values.toArray())
        if (entry.isString()) result << entry.toString();
    return result;
}

std::optional<Report> decode(const QJsonObject& payload, QString& error) {
    Report report;
    report.ticker = payload["ticker"].toString().trimmed().toUpper();
    report.company = payload["entityName"].toString();
    report.assembled = QDateTime::fromString(payload["assembledAt"].toString(), Qt::ISODate).toUTC();
    if (!report.assembled.isValid()) report.assembled = QDateTime::currentDateTimeUtc();
    error = "SEC returned invalid financial data. Check the helper version.";
    const auto statements = payload["statements"];
    if (!statements.isUndefined() && (!statements.isArray() || statements.toArray().size() > 32)) return {};
    QSet<QString> seen;
    for (const auto& value : statements.toArray()) {
        const auto item = value.toObject();
        Line line;
        line.metric = item["metric"].toString();
        line.group = item["group"].toString();
        line.label = item["label"].toString();
        line.unit = item["unit"].toString();
        const QString expected = line.metric == "basic_eps" || line.metric == "diluted_eps" ? "USD/shares"
            : line.metric == "diluted_shares" ? "shares" : "USD";
        if (line.metric.isEmpty() || seen.contains(line.metric) || line.label.isEmpty() || line.unit != expected
            || (line.group != "income" && line.group != "balance" && line.group != "cash")
            || !readHistory(item["annual"], line.annual, annualLimit, line.unit)
            || !readHistory(item["quarterly"], line.quarterly, quarterlyLimit, line.unit)) return {};
        seen.insert(line.metric);
        line.annualWarnings = strings(item["annualWarnings"]);
        line.quarterlyWarnings = strings(item["quarterlyWarnings"]);
        if (!line.annual.isEmpty() || !line.quarterly.isEmpty()) report.lines.append(std::move(line));
    }
    const QSet<QString> meta{"ticker", "entityName", "cik", "period_end", "source_form", "statements", "assembledAt"};
    for (auto it = payload.begin(); it != payload.end(); ++it) {
        if (meta.contains(it.key())) continue;
        if (report.latest.size() >= 64) return {};
        report.latest.append(latest(it.key(), it.value()));
    }
    if (report.lines.isEmpty() && report.latest.isEmpty()) return {};
    error.clear();
    return report;
}

QList<QDate> Report::ends(const QString& group, Cadence cadence) const {
    QSet<QDate> dates;
    for (const auto& line : lines) {
        if (!group.isEmpty() && line.group != group) continue;
        for (auto date : line.series(cadence).keys()) dates.insert(date);
    }
    auto ordered = dates.values();
    std::sort(ordered.begin(), ordered.end());
    const int limit = cadence == Cadence::Annual ? annualLimit : quarterlyLimit;
    if (ordered.size() > limit) ordered = ordered.last(limit);
    return ordered;
}

QString exact(double value) {
    if (value == 0) return "0";
    return QLocale(QLocale::English, QLocale::UnitedStates).toString(value, 'f', QLocale::FloatingPointShortest);
}

QString compact(double value) {
    if (value == 0) return "0";
    constexpr const char* suffix[]{"", "K", "M", "B", "T"};
    int scale = 0;
    while (std::abs(value) >= 1000 && scale < 4) { value /= 1000; ++scale; }
    auto amount = QString::number(value, 'f', 2);
    if (amount.endsWith(".00")) amount.chop(3);
    else if (amount.endsWith('0')) amount.chop(1);
    if (std::abs(value) < 0.01) amount = QString::number(value, 'g', 3);
    return amount + QString::fromLatin1(suffix[scale]);
}

QString sourceScope(const QJsonObject& source) {
    return source["concept"].toString() == "ResearchAndDevelopmentExpenseExcludingAcquiredInProcessCost"
        ? QStringLiteral("Excludes acquired in-process R&D cost") : QString();
}

QString valueScope(const QJsonObject& point) {
    // A later filing can repeat the same amount under the usual concept. The selected source decides.
    if (!point["derived"].toBool()) return sourceScope(point["selectedSource"].toObject());
    // A derived value lists the sources of all its inputs without saying which input each belongs to.
    const auto sources = point["sources"].toArray();
    QString scope;
    qsizetype narrower = 0;
    for (const auto& entry : sources) {
        const auto text = sourceScope(entry.toObject());
        if (text.isEmpty()) continue;
        scope = text;
        ++narrower;
    }
    return narrower == 0 || narrower == sources.size()
        ? scope : QStringLiteral("Some sources exclude acquired in-process R&D cost");
}

QString unitName(const QString& unit) {
    if (unit == "USD/shares") return "USD/share";
    return unit.isEmpty() ? QStringLiteral("Unknown") : unit;
}
} // namespace secFinancials
