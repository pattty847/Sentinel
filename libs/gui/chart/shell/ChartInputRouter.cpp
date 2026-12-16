#include "ChartInputRouter.hpp"
#include "chart/core/ChartViewController.hpp"
#include <QKeyEvent>
#include <QLineF>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QQuickItem>
#include <QWheelEvent>

static_assert(int(Qt::NoScrollPhase) == chart::WheelInterpreter::kNoScrollPhase);
static_assert(int(Qt::ScrollEnd) == chart::WheelInterpreter::kScrollEnd);

GridViewState* chart::ChartInputRouter::getViewState() const { return view_.viewPtr(); }
bool chart::ChartInputRouter::isVisible() const { return item_.isVisible(); }
void chart::ChartInputRouter::update() { item_.update(); }
namespace chart {
using sketch::Intent;
constexpr int drawHoldMs = 300;

ChartInputRouter::ChartInputRouter(QQuickItem& item, ChartViewController& view, DrawingMailbox& drawings)
    : editor(item,drawings), drawings_(drawings), item_(item), view_(view) {
    hold_.setSingleShot(true);
    hold_.setTimerType(Qt::PreciseTimer);
    // The timer may run before queued mouse events. Show the cue without
    // deciding intent until we know when the pointer actually moved.
    QObject::connect(&hold_, &QTimer::timeout, &item, [this] {
        if (intent_.state()==Intent::Pending && canDraw()) {
            item_.forceActiveFocus(Qt::MouseFocusReason);
            sample(origin_);
        }
    });
}

void ChartInputRouter::select(const QString& symbol) {
    cancel();
    drawings_.select(symbol);
    editor.refresh();
}

bool ChartInputRouter::canDraw() const {
    return drawings_.pressCamera.valid && drawings_.camera.valid && !view_.flags().reseedPrice;
}

void ChartInputRouter::cancelDrawing() {
    if (intent_.state()!=Intent::Pan) cancel();
}

void ChartInputRouter::cancel() {
    hold_.stop();
    const bool pan = intent_.state() == Intent::Pan;
    intent_.cancel();
    if (pan) view_.commands().endPanAt();
    if (drawings_.dragging()) {
        drawings_.endDrag(true);
        editor.refresh();
    }
    editor.pointer(false);
    clearPreview();
}

void ChartInputRouter::clearPreview() {
    if (!drawings_.preview.empty()) {
        drawings_.preview.clear();
        ++drawings_.revision;
        update();
    }
}

bool ChartInputRouter::route(QEvent* e) {
    switch (e->type()) {
    case QEvent::WindowDeactivate: case QEvent::Hide:
        editor.interrupted(true);
        cancel();
        break;
    case QEvent::Show: case QEvent::WindowActivate: editor.interrupted(false); break;
    case QEvent::UngrabMouse: cancel(); break;
    case QEvent::NativeGesture: cancelDrawing(); break;
    case QEvent::KeyPress: {
        if (!item_.hasActiveFocus()) break;
        auto& key=*static_cast<QKeyEvent*>(e);
        if (intent_.state()==Intent::Idle && !drawings_.dragging()) return editor.key(key);
        if (drawings_.dragging() && (key.key()==Qt::Key_Tab || key.key()==Qt::Key_Backtab)) return true;
        if (key.key()==Qt::Key_Escape) { cancel(); return true; }
        break;
    }
    default: break;
    }
    return nativeGesture(e);
}

void ChartInputRouter::mousePress(QMouseEvent* event) {
    if (!getViewState() || !isVisible() || event->button()!=Qt::LeftButton) {
        event->ignore();
        return;
    }
    cancel();
    origin_ = event->position();
    editor.pointer(true);
    if (!view_.flags().reseedPrice && drawings_.startDrag(origin_)) {
        item_.forceActiveFocus(Qt::MouseFocusReason);
        editor.refresh();
        event->accept();
        return;
    }
    pressTimestamp_ = event->timestamp();
    drawings_.pressCamera = view_.flags().reseedPrice ? TimeAxisMapping{} : drawings_.camera;
    elapsed_.start();
    intent_.begin({origin_.x(),origin_.y()},drawHoldMs,5);
    hold_.start(drawHoldMs);
    event->accept();
}

void ChartInputRouter::sample(QPointF at) {
    auto& stroke = drawings_.preview;
    if (!stroke.empty()) {
        auto last = stroke.back().pos;
        if (last.x==at.x() && last.y==at.y()) return;
    }
    if (stroke.size()>=8192) stroke.pop_back();
    stroke.push_back({{at.x(),at.y()},int(elapsed_.elapsed())});
    ++drawings_.revision;
    update();
}

void ChartInputRouter::advance(const QMouseEvent& event) {
    if (intent_.state()==Intent::Idle) return;
    const auto at = event.position();
    const auto before = intent_.state();
    const auto delta = pressTimestamp_ && event.timestamp() >= pressTimestamp_
        ? event.timestamp()-pressTimestamp_ : quint64(elapsed_.elapsed());
    const auto state = intent_.update({at.x(),at.y()},int(std::min<quint64>(delta,drawHoldMs)));
    if (state==Intent::Pending) return;
    hold_.stop();
    if (state==Intent::Pan) {
        if (before==Intent::Pending) {
            clearPreview();
            view_.commands().beginPanAt(origin_.x(),origin_.y());
        }
        view_.commands().updatePanAt(at.x(),at.y());
        return;
    }
    if (!canDraw()) { cancel(); return; }
    if (drawings_.draft) { drawings_.accept(); editor.refresh(); }
    if (drawings_.preview.empty()) {
        item_.forceActiveFocus(Qt::MouseFocusReason);
        sample(origin_);
    }
    if (drawings_.preview.size()>1 || QLineF(origin_,at).length()>5)
        sample(drawings_.toPress(at));
}

void ChartInputRouter::mouseMove(QMouseEvent* event) {
    if (drawings_.dragging()) { drawings_.dragTo(event->position()); update(); }
    else advance(*event);
    event->accept();
}

void ChartInputRouter::mouseRelease(QMouseEvent* event) {
    if (event->button()!=Qt::LeftButton) return;
    const auto at=event->position();
    if (drawings_.dragging()) {
        drawings_.dragTo(at);
        drawings_.endDrag(false);
        editor.sync(at.toPoint(),false);
    } else {
        if (intent_.state()!=Intent::Pan) advance(*event);
        if (intent_.state()==Intent::Draw) {
            drawings_.finishStroke();
            editor.sync(at.toPoint(),true);
        } else if (intent_.state()==Intent::Pending && canDraw()) {
            const bool changed=drawings_.edit(drawings_.hit(at));
            if (drawings_.draft) item_.forceActiveFocus(Qt::MouseFocusReason);
            if (changed) editor.sync(at.toPoint(),true);
        }
    }
    cancel();
    event->accept();
}
} // namespace chart

void chart::ChartInputRouter::wheel(QWheelEvent *event) {
  if (!getViewState() || !isVisible() || !getViewState()->isTimeWindowValid()) {
    event->ignore();
    return;
  }
  cancelDrawing();
  // Shift+wheel scales price only; macOS delivers it as a
  // horizontal delta, so whichever axis moved is used. A price zoom takes price over.
  const bool shift = event->modifiers() & Qt::ShiftModifier;
  const int angle = shift && event->angleDelta().y() == 0 ? event->angleDelta().x() : event->angleDelta().y();
  if (shift) getViewState()->setAutoPriceScale(false);
  const QPointF at = event->position();
  view_.zoom().wheelZoom(angle, event->pixelDelta().isNull(), event->phase(),
            event->source() == Qt::MouseEventSynthesizedBySystem,
            at.x(), at.y(), !shift, true, chart::ZoomController::WheelRoute::Chart);
  update();
  event->accept();
}

bool chart::ChartInputRouter::nativeGesture(QEvent* e) {
  if (e->type() == QEvent::NativeGesture) {
    auto* gesture = static_cast<QNativeGestureEvent*>(e);
    switch (gesture->gestureType()) {
    case Qt::ZoomNativeGesture: {
      const QPointF at = gesture->position();
      const bool shift = gesture->modifiers() & Qt::ShiftModifier;
      if (shift && getViewState()) getViewState()->setAutoPriceScale(false);
      view_.zoom().zoomContinuousFor(1.0 + gesture->value(), at.x(), at.y(), !shift, true,
                                      chart::ZoomController::kGestureSafetyMs);
      gesture->accept();
      return true;
    }
    case Qt::EndNativeGesture:
      view_.zoom().endWheelGesture(); // a held axis drag is not ended by a pinch
      gesture->accept();
      return true;
    case Qt::BeginNativeGesture:
      gesture->accept();
      return true;
    default:
      break;
    }
  }
  return false;
}
