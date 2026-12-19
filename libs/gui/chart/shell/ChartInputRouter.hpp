#pragma once
#include "drawing/DrawingEditor.hpp"
#include <QElapsedTimer>
#include <QTimer>

class QEvent;
class QKeyEvent;
class QMouseEvent;
class QPointF;
class QQuickItem;
class QWheelEvent;
class GridViewState;
namespace chart { class ChartViewController; class CrosshairLayer; }

namespace chart {
class ChartInputRouter {
public:
    ChartInputRouter(QQuickItem&, ChartViewController&, DrawingMailbox&, CrosshairLayer&);
    DrawingEditor editor;
    bool route(QEvent*);
    void select(const QString& symbol);
    void cancelDrawing();
    void mousePress(QMouseEvent* event);
    void mouseMove(QMouseEvent* event);
    void mouseRelease(QMouseEvent* event);
    void wheel(QWheelEvent* event);
    bool nativeGesture(QEvent* event);
    // The pointer mode (the crosshair setting): on, the item takes hover moves, shows the
    // cross cursor and feeds the crosshair layer; off, the regular arrow and no guides.
    void setCrosshair(bool on);
    bool crosshair() const;
private:
    bool keyPress(QKeyEvent&);
    void point(QPointF at);
    void repoint();
    void leave();
    GridViewState* getViewState() const;
    bool isVisible() const;
    void update();
    void cancel();
    void clearPreview();
    void advance(const QMouseEvent&);
    bool canDraw() const;
    quint64 pressTimestamp_ = 0;
    void sample(QPointF at);
    DrawingMailbox& drawings_;
    QTimer hold_;
    QElapsedTimer elapsed_;
    sketch::Intent intent_;
    QPointF origin_;
    QQuickItem& item_;
    ChartViewController& view_;
    CrosshairLayer& crosshair_;
    bool zoneFresh_ = false; // the crosshair's zone table matches the chart zone
};
}
