#pragma once
#include "drawing/Geometry.hpp"
#include "render/TimeAxisMapping.hpp"
#include <QString>
#include <map>

namespace chart {
struct Drawing {
    sketch::Shape shape;
    // Independent endpoint pairs in epoch milliseconds and price.
    std::vector<QPointF> segments;
};
Drawing recognizeDrawing(const sketch::Stroke&, const TimeAxisMapping&);

// The GUI writes between syncs. Render sync reads in place with the GUI blocked.
struct DrawingMailbox {
    using Collection = std::vector<Drawing>;
    std::map<QString, Collection> symbols;
    Collection* active = nullptr;
    sketch::Stroke preview;
    // Fit in press-frame pixels even if the market advances between events.
    TimeAxisMapping camera, pressCamera;
    QPointF toPress(QPointF at) const;
    QPointF fromPress(sketch::Point p) const;
    uint64_t revision = 0;
    void select(const QString& symbol);
    void commit();
    bool undo();
};
}
