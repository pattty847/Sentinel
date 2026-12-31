#pragma once
#include "drawing/DrawingEditor.hpp"
#include "chart/core/ChartPorts.hpp"
#include "chart/core/Crosshair.hpp"
#include <functional>
#include <optional>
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
    std::function<void(const crosshair::Pointer&)> onPointer; // the guides' pointer moved or left
    bool route(QEvent*);
    void select(const QString& symbol);
    void cancelDrawing();
    void mousePress(QMouseEvent* event);
    void mouseMove(QMouseEvent* event);
    void mouseRelease(QMouseEvent* event);
    void wheel(QWheelEvent* event);
    bool nativeGesture(QEvent* event);
    // The plot's view keys on a time axis: F frames the recent candles, arrows and Shift+WASD
    // pan. True when the key was taken. An execution axis, and any other owner of the
    // keyboard, take none of them.
    bool viewKey(int key, Qt::KeyboardModifiers modifiers, bool autoRepeat);
    // The pointer mode (the crosshair setting): on, the item takes hover moves, shows the
    // cross cursor and feeds the crosshair layer; off, the regular arrow and no guides.
    void setCrosshair(bool on);
    bool crosshair() const;
    // The pointer over a pane below the price plot, at the shared x: the time cursor without a
    // price. `pane` identifies the owner, so a late leave of one pane never hides another's.
    void paneCursor(const void* pane, double x, bool inside);
    void arrowCursor(double x, double y, bool inside);
    // Reads a still pointer again: its candle, clock and price format.
    void repoint();
private:
    bool itemHover(QEvent*);
    bool keyPress(QKeyEvent&);
    bool ownsKeys() const;
    void point(QPointF at, const void* pane = nullptr);
    std::pair<qint64, qint64> clockWindow(std::pair<qint64, qint64> shown);
    void leave(const void* pane = nullptr); // nullptr: the price plot
    GridViewState* getViewState() const;
    bool isVisible() const;
    void update();
    void interruptGesture();
    void cancel();
    void clearPreview();
    void advance(const QMouseEvent&);
    bool canDraw() const;
    quint64 pressTimestamp_ = 0;
    void sample(QPointF at);
    bool beginTool(const QMouseEvent&);
    void releaseStroke(const QMouseEvent&);
    // The left button is still down after its gesture was cancelled.
    bool spentPress() const {
        return pressed_ && !placing_ && !drawings_.ruler && !drawings_.dragging() && intent_.state()==sketch::Intent::Idle;
    }
    bool placing_=false;
    bool pressed_=false; // the left button is down
    DrawingMailbox& drawings_;
    QTimer hold_;
    QElapsedTimer elapsed_;
    sketch::Intent intent_;
    QPointF origin_;
    QQuickItem& item_;
    ChartViewController& view_;
    CrosshairLayer& crosshair_;
    const void* cursorPane_ = nullptr; // who placed the pointer; compared, never followed
    std::optional<QPointF> cursor_; // where it is, item px, before any snap; empty: outside
    std::pair<qint64, qint64> clockWindow_{}; // the window the crosshair's execution clock was read for
    bool zoneFresh_ = false; // the crosshair's zone table matches the chart zone
    std::vector<CandleBar> bars_; // reused by the hovered candle's lookup
};
}
