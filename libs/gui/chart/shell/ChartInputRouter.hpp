#pragma once
#include "drawing/ChartDrawing.hpp"
#include <QElapsedTimer>
#include <QTimer>

class QEvent;
class QMouseEvent;
class QQuickItem;
class QWheelEvent;
class GridViewState;
namespace chart { class ChartViewController; }

namespace chart {
class ChartInputRouter {
public:
    ChartInputRouter(QQuickItem&, ChartViewController&, DrawingMailbox&);
    bool route(QEvent*);
    void select(const QString& symbol);
    void cancel();
    void mousePress(QMouseEvent* event);
    void mouseMove(QMouseEvent* event);
    void mouseRelease(QMouseEvent* event);
    void wheel(QWheelEvent* event);
    bool nativeGesture(QEvent* event);
private:
    GridViewState* getViewState() const;
    bool isVisible() const;
    void update();
    void advance(QPointF at);
    void sample(QPointF at);
    DrawingMailbox& drawings_;
    QTimer hold_;
    QElapsedTimer elapsed_;
    sketch::Intent intent_;
    QPointF origin_;
    QQuickItem& item_;
    ChartViewController& view_;
};
}
