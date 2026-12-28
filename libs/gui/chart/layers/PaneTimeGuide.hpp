#pragma once
// The chart's one time cursor, drawn in a pane: the same dashed device-pixel column the price plot
// draws (CrosshairLayer), at the same xDev, over this pane's height. Render thread.
#include "chart/core/Crosshair.hpp"
#include <QColor>
#include <QRectF>
#include <QSGGeometry>

class QSGNode;
class QSGGeometryNode;
class QSGOpacityNode;

namespace chart {
struct GuideInk {
    uchar rgba[4]; // premultiplied
    static GuideInk standard();
};
QSGGeometry::ColoredPoint2D* appendGuideQuad(QSGGeometry::ColoredPoint2D*, float x0, float x1, float y0, float y1, const GuideInk&);
// Dashes down `heightDev` device px at column `xDev`, from `origin` (logical px).
QSGGeometry::ColoredPoint2D* appendGuideColumn(QSGGeometry::ColoredPoint2D*, int xDev, int heightDev, double dpr,
                                               QPointF origin, const GuideInk&);

class PaneTimeGuide {
public:
    QSGNode* createRoot();
    void sync(const crosshair::TimeReadout& cursor, const QRectF& plot, double dpr);
    bool shown() const { return key_.shown; }
private:
    struct Key {
        bool shown = false;
        int xDev = 0, heightDev = 0;
        double dpr = 0;
        QPointF origin;
        bool operator==(const Key&) const = default;
    };
    QSGOpacityNode* gate_ = nullptr;
    QSGGeometryNode* mesh_ = nullptr;
    int capacity_ = 0; // dashes
    Key key_;
};
} // namespace chart
