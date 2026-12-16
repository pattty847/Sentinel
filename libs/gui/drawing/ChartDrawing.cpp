#include "drawing/ChartDrawing.hpp"
#include <cmath>

namespace chart {
Drawing recognizeDrawing(const sketch::Stroke& stroke, const TimeAxisMapping& camera) {
    const auto fit = sketch::analyze(stroke);
    Drawing result{fit.choice(60), {}};
    if (!camera.valid || fit.diagonal < 8) return result;
    auto append = [&](sketch::Point p) {
        result.segments.emplace_back(camera.screenXToTime(p.x), camera.screenYToPrice(p.y));
    };
    if (result.shape == sketch::Shape::Ink) {
        for (size_t i = 1; i < stroke.size(); ++i) {
            append(stroke[i-1].pos);
            append(stroke[i].pos);
        }
        return result;
    }
    const auto& path = fit.fit(result.shape).path;
    if (result.shape == sketch::Shape::Bracket) {
        const auto a = path[0], z = path[2];
        const bool extension = a.y > z.y;
        for (double ratio : {0., .236, .382, .5, .618, .786, 1., 1.272, 1.618}) {
            if (!extension && ratio > 1) break;
            const double y = extension ? std::lerp(a.y,z.y,ratio) : std::lerp(z.y,a.y,ratio);
            append({a.x,y});
            append({z.x,y});
        }
    } else {
        for (size_t i = 1; i < path.size(); ++i) {
            append(path[i-1]);
            append(path[i]);
        }
    }
    return result;
}

QPointF DrawingMailbox::toPress(QPointF at) const {
    return {pressCamera.timeToScreenX(camera.screenXToTime(at.x())),
            pressCamera.priceToScreenY(camera.screenYToPrice(at.y()))};
}

QPointF DrawingMailbox::fromPress(sketch::Point p) const {
    return {camera.timeToScreenX(pressCamera.screenXToTime(p.x)),
            camera.priceToScreenY(pressCamera.screenYToPrice(p.y))};
}

void DrawingMailbox::select(const QString& symbol) {
    active = symbol.isEmpty() ? nullptr : &symbols[symbol];
    camera = pressCamera = {};
    preview.clear();
    ++revision;
}

void DrawingMailbox::commit() {
    if (active && camera.valid && pressCamera.valid && preview.size() > 1) {
        auto drawing = recognizeDrawing(preview, pressCamera);
        if (!drawing.segments.empty()) active->push_back(std::move(drawing));
    }
    preview.clear();
    ++revision;
}

bool DrawingMailbox::undo() {
    if (!active || active->empty()) return false;
    active->pop_back();
    ++revision;
    return true;
}
}
