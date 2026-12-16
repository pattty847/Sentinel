#include "Recording.hpp"
#include <QFile>
#include <QStringList>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <cmath>

namespace sketch {
namespace {
const QStringList names{"Line", "Ellipse", "Rectangle", "Retracement", "Extension", "Freehand"};
}

QString name(Tool tool) { return names.at(int(tool)); }

Tool interpret(Shape shape, const Stroke& stroke) {
    switch (shape) {
    case Shape::Line: return Tool::Line;
    case Shape::Box: return Tool::Box;
    case Shape::Ellipse: return Tool::Ellipse;
    case Shape::Bracket:
        return stroke.front().pos.y < stroke.back().pos.y ? Tool::Retracement : Tool::Extension;
    default: return Tool::Ink;
    }
}

Shape shapeForTool(Tool tool) {
    switch (tool) {
    case Tool::Line: return Shape::Line;
    case Tool::Box: return Shape::Box;
    case Tool::Ellipse: return Shape::Ellipse;
    case Tool::Retracement:
    case Tool::Extension: return Shape::Bracket;
    default: return Shape::Ink;
    }
}

bool save(const QString& file, const Recording& item) {
    QJsonArray samples;
    for (const auto& s : item.stroke) samples.append(QJsonArray{s.pos.x, s.pos.y, s.ms});
    const QJsonObject json{{"schema", 1}, {"width", item.width}, {"height", item.height},
                           {"pan", item.pan}, {"holdMs", item.holdMs}, {"threshold", item.threshold},
                           {"intended", name(item.intended)}, {"predicted", name(item.predicted)},
                           {"samples", samples}};
    const auto bytes = QJsonDocument(json).toJson(QJsonDocument::Compact);
    QSaveFile dest(file);
    return dest.open(QIODevice::WriteOnly) && dest.write(bytes) == bytes.size() && dest.commit();
}

bool load(const QString& file, Recording& out) {
    QFile src(file);
    if (!src.open(QIODevice::ReadOnly) || src.size() > 4 * 1024 * 1024) return false;
    const auto json = QJsonDocument::fromJson(src.readAll()).object();
    if (json["schema"].toInt() != 1) return false;
    Recording item;
    item.width = json["width"].toInt();
    item.height = json["height"].toInt();
    item.pan = json["pan"].toDouble();
    item.holdMs = json["holdMs"].toInt(-1);
    item.threshold = json["threshold"].toDouble(-1);
    const int intended = names.indexOf(json["intended"].toString());
    const int predicted = names.indexOf(json["predicted"].toString());
    if (intended < 0 || predicted < 0 || item.width < 1 || item.height < 1 ||
        item.width > 65536 || item.height > 65536 || std::abs(item.pan) > 65536 ||
        item.holdMs < 0 || item.holdMs > 5000 || item.threshold < 0 || item.threshold > 100) return false;
    item.intended = Tool(intended);
    item.predicted = Tool(predicted);
    const auto points = json["samples"].toArray();
    if (points.size() < 2 || points.size() > 32768) return false;
    int prev = 0;
    for (const auto& row : points) {
        const auto v = row.toArray();
        if (v.size() != 3 || !v[0].isDouble() || !v[1].isDouble()) return false;
        const double x = v[0].toDouble(), y = v[1].toDouble();
        const int ms = v[2].toInt(-1);
        if (ms < prev || ms > 300000 || x < 0 || y < 0 || x > item.width || y > item.height) return false;
        item.stroke.push_back({{x,y}, ms});
        prev = ms;
    }
    if (analyze(item.stroke).diagonal < 8) return false;
    out = std::move(item);
    return true;
}
} // namespace sketch
