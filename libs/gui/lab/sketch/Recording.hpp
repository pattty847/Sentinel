#pragma once

#include "drawing/Geometry.hpp"
#include <QString>

namespace sketch {
enum class Tool { Line, Ellipse, Box, Retracement, Extension, Ink };
QString name(Tool tool);
Tool interpret(Shape shape, const Stroke& stroke);
Shape shapeForTool(Tool tool);

struct Recording {
    Stroke stroke;
    int width = 0, height = 0;
    double pan = 0;
    Tool intended = Tool::Ink;
    Tool predicted = Tool::Ink;
    int holdMs = 300;
    double threshold = 60;
};
bool save(const QString& file, const Recording& item);
bool load(const QString& file, Recording& out);
} // namespace sketch
