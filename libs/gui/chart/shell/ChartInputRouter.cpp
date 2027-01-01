#include "ChartInputRouter.hpp"
#include "chart/core/CandleHover.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/layers/CrosshairLayer.hpp"
#include "models/ChartInstrument.hpp"
#include "models/DisplayTime.hpp"
#include "models/PriceUnits.hpp"
#include "render/GridViewState.hpp"
#include <QApplication>
#include <QHoverEvent>
#include <QTimeZone>
#include <algorithm>
#include <QKeyEvent>
#include <QLineF>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QWheelEvent>

static_assert(int(Qt::NoScrollPhase) == chart::WheelInterpreter::kNoScrollPhase);
static_assert(int(Qt::ScrollEnd) == chart::WheelInterpreter::kScrollEnd);

GridViewState* chart::ChartInputRouter::getViewState() const { return view_.viewPtr(); }
bool chart::ChartInputRouter::isVisible() const { return item_.isVisible(); }
void chart::ChartInputRouter::update() { item_.update(); }
namespace chart {
using sketch::Intent;
constexpr int drawHoldMs = 300;

namespace {
// Lower panes share the price plot's x axis and supply their own y bounds.
bool insidePlot(const QQuickItem& item, QPointF at, bool fromPane) {
    return at.x() >= 0 && at.x() < item.width() && (fromPane || (at.y() >= 0 && at.y() < item.height()));
}

// The chart zone's offsets around the displayed window [start, end), one window span (at
// least a day) beyond each side, so the drawn camera's time under a still pointer finds
// its offset while the window glides, follows or switches timeframe.
// Every transition in the cover is kept; the table is rebuilt in place.
void buildZoneTable(crosshair::ZoneTable& table, qint64 start, qint64 end) {
    const qint64 span = std::max<qint64>(end - start, 86400000);
    table.reset(start - span, end + span);
    auto& display = DisplayTime::instance();
    table.add(table.coverFromMs, display.offsetSeconds(table.coverFromMs));
    if (display.zoneId() == "UTC") return;
    const QTimeZone zone = display.timeZone();
    QDateTime at = QDateTime::fromMSecsSinceEpoch(table.coverFromMs, QTimeZone::UTC);
    for (auto next = zone.nextTransition(at); next.atUtc.isValid(); next = zone.nextTransition(at)) {
        const qint64 ms = next.atUtc.toMSecsSinceEpoch();
        if (ms >= table.coverToMs) break;
        table.add(ms, next.offsetFromUtc);
        at = next.atUtc;
    }
}
} // namespace

ChartInputRouter::ChartInputRouter(QQuickItem& item, ChartViewController& view, DrawingMailbox& drawings,
                                   CrosshairLayer& crosshair)
    : editor(item,drawings,&view), drawings_(drawings), item_(item), view_(view), crosshair_(crosshair) {
    setCrosshair(crosshair_.enabled());
    // A zone or display-unit change re-reads the readout under a still pointer.
    QObject::connect(&DisplayTime::instance(), &DisplayTime::zoneChanged, &item, [this] { zoneFresh_ = false; repoint(); });
    // Another candle or window under a still pointer. An execution axis has no candle to stand
    // on: it follows the window here, and its own candles and timeframe below.
    onCandleHoverChange(view, &item, [this] { if (!instrument::executionAxis(view_.session().symbol)) repoint(); });
    if (auto* state = getViewState())
        QObject::connect(state, &GridViewState::viewportChanged, &item,
                         [this] { if (instrument::executionAxis(view_.session().symbol)) repoint(); });
    QObject::connect(&PriceUnits::instance(), &PriceUnits::unitChanged, &item, [this](const QString& symbol) {
        if (symbol!=view_.session().symbol) return;
        drawings_.unit=PriceUnits::instance().unitFor(symbol);
        repoint();
        update();
    });
    // A candle can arrive under a still pointer without moving the view.
    QObject::connect(&view, &ChartViewController::candlesChanged, &item, [this](const QString& symbol) {
        if (!instrument::executionAxis(symbol)) return;
        clockWindow_ = {};
        repoint();
    });
    QObject::connect(&view, &ChartViewController::timeframeChanged, &item, [this] {
        if (instrument::liveSeries(view_.session().symbol)) {
            clockWindow_ = {};
            repoint();
        }
    });
    QObject::connect(&editor, &DrawingEditor::aimStale, &item, [this] { repoint(); });
    drawings.viewMoved = [this] {
        if (cursor_) QMetaObject::invokeMethod(&editor, [this] { repoint(); }, Qt::QueuedConnection);
    };
    view.keyboardPan().setOwnsKeys([this] { return ownsKeys(); });
    QObject::connect(&view.keyboardPan(), &KeyboardPan::polishRequested, &item, [this] { item_.polish(); });
    hold_.setSingleShot(true);
    hold_.setTimerType(Qt::PreciseTimer);
    // The timer may run before queued mouse events. Show the cue without
    // deciding intent until we know when the pointer actually moved.
    QObject::connect(&hold_, &QTimer::timeout, &item, [this] {
        if (intent_.state()==Intent::Pending && !drawings_.hidden && canDraw()) {
            item_.forceActiveFocus(Qt::MouseFocusReason);
            sample(origin_);
        }
    });
}

void ChartInputRouter::select(const QString& symbol) {
    view_.keyboardPan().stop();
    cancel();
    editor.disarm();
    clockWindow_ = {};
    drawings_.select(instrument::liveSeries(symbol) ? QString{} : symbol);
    drawings_.unit=PriceUnits::instance().unitFor(symbol);
    editor.refresh();
    repoint(); // the new symbol's display unit
}

bool ChartInputRouter::canDraw() const {
    // Drawings are anchored to and labelled in time: none on an axis that counts executions.
    return drawings_.pressCamera.valid && drawings_.camera.valid && !view_.flags().reseedPrice &&
           !instrument::executionAxis(view_.session().symbol);
}

void ChartInputRouter::cancelDrawing() {
    editor.disarm();
    interruptGesture();
}

void ChartInputRouter::interruptGesture() {
    // Zoom cancels an in-flight press, but the next click can still place the level.
    placing_=false;
    if (intent_.state()!=Intent::Pan) cancel();
}

void ChartInputRouter::cancel() {
    hold_.stop();
    if (placing_) { placing_=false; editor.disarm(); }
    if (drawings_.ruler) {
        drawings_.ruler.reset();
        ++drawings_.revision;
        update();
    }
    const bool pan = intent_.state() == Intent::Pan;
    intent_.cancel();
    if (pan) view_.commands().endPanAt();
    if (drawings_.dragging()) {
        drawings_.endDrag(true);
        editor.refresh();
    }
    editor.pointer(false);
    clearPreview();
    editor.clearAim();
    if (drawings_.magnet) repoint(); // the guides are free again
}

void ChartInputRouter::clearPreview() {
    if (!drawings_.preview.empty() || drawings_.strokeStart) {
        drawings_.preview.clear();
        drawings_.strokeStart.reset();
        ++drawings_.revision;
        update();
    }
}

void ChartInputRouter::setCrosshair(bool on) {
    crosshair_.setEnabled(on);
    item_.setAcceptHoverEvents(on);
    if (on) item_.setCursor(Qt::CrossCursor);
    else item_.unsetCursor();
    leave(cursorPane_);
    update();
}

bool ChartInputRouter::crosshair() const { return crosshair_.enabled(); }

// The pointer at `at` (item px): the guides follow it inside the item and hide outside.
// The zone's offsets cover the displayed window and beyond, and the hovered candle's start;
// the render thread looks up the drawn camera's time at the pointer.
void ChartInputRouter::point(QPointF at, const void* pane) {
    if (!insidePlot(item_, at, pane != nullptr)) return leave(pane);
    cursorPane_ = pane;
    cursor_ = at;
    crosshair::Pointer pointer{true, at.x(), pane ? 0 : at.y(), pane != nullptr};
    // A cancelled press places nothing more, so it is offered no target until its release.
    if (pane || spentPress()) editor.clearAim();
    else editor.guide(pointer, intent_.state());
    if (!crosshair_.enabled()) {
        if (onPointer) onPointer(pointer);
        return;
    }
    const auto& symbol = view_.session().symbol;
    const crosshair::Format format{PriceUnits::instance().unitFor(symbol), instrument::calendarBars(symbol)};
    const auto bar = hoveredBar(view_, pointer, bars_);
    bool rebuilt = false;
    if (auto* state = getViewState()) {
        const auto [start, end] = clockWindow(view_.realWindow(state->displayedTimeWindow()));
        auto& zone = crosshair_.zone();
        const qint64 from = bar.coverFrom(start);
        rebuilt = !zoneFresh_ || !zone.covers(from, end);
        if (rebuilt) buildZoneTable(zone, from, end);
        zoneFresh_ = true;
    }
    if (!rebuilt && pointer == crosshair_.pointer() && format == crosshair_.format() && bar == crosshair_.bar()) return;
    crosshair_.setBar(bar);
    crosshair_.setFormat(format);
    crosshair_.setPointer(pointer);
    if (onPointer) onPointer(pointer);
    update();
}

// The exchange times the displayed window covers: the window itself on a clock axis. When
// the axis counts executions, the crosshair first takes the times of the candles there.
std::pair<qint64, qint64> ChartInputRouter::clockWindow(std::pair<qint64, qint64> shown) {
    auto& clock = crosshair_.executions();
    const auto& session = view_.session();
    const bool executions = instrument::executionAxis(session.symbol);
    if (!executions && !clock.active) return shown;
    if (clockWindow_ != shown || clock.interval != session.timeframeMs || !executions) {
        // One window beyond each side: a gliding camera draws outside the displayed one.
        const qint64 span = shown.second - shown.first;
        view_.captureExecutionClock(shown.first - span, shown.second + span, clock);
        clockWindow_ = shown;
        update();
    }
    if (!executions) return shown;
    const auto range = clock.range();
    return {range.first, range.second};
}

void ChartInputRouter::repoint() {
    if (cursor_ && (crosshair_.enabled() || drawings_.magnet)) point(*cursor_, cursorPane_);
}

void ChartInputRouter::arrowCursor(double x, double y, bool inside) {
    if (crosshair_.enabled()) return;
    if (inside) point({x, y});
    else leave();
}

void ChartInputRouter::paneCursor(const void* pane, double x, bool inside) {
    if (inside) point({x, 0}, pane);
    else leave(pane);
}

void ChartInputRouter::leave(const void* pane) {
    // The next item is entered before the last one is left: only the owner hides the cursor.
    if (pane != cursorPane_) return;
    cursorPane_ = nullptr;
    cursor_.reset();
    if (!drawings_.ruler && !drawings_.dragging()) editor.clearAim();
    if (onPointer) onPointer({});
    if (!crosshair_.pointer().inside) return;
    crosshair_.setPointer({});
    update();
}

bool ChartInputRouter::itemHover(QEvent* e) {
    // In arrow mode the QML HoverHandler owns exits. Qt can still send the item
    // a HoverLeave before an in-bounds move.
    if (!crosshair_.enabled()) return false;
    if (e->type() == QEvent::HoverLeave) {
        leave();
        return false;
    }
    // Accept enter and move so the chart keeps getting moves (QQuickItem ignores hover).
    point(static_cast<QHoverEvent*>(e)->position());
    e->accept();
    return true;
}

bool ChartInputRouter::route(QEvent* e) {
    switch (e->type()) {
    case QEvent::HoverEnter: case QEvent::HoverMove: case QEvent::HoverLeave:
        return itemHover(e);
    case QEvent::FocusOut:
        if (drawings_.ruler || placing_) cancel();
        editor.focusLost();
        break;
    case QEvent::WindowDeactivate: case QEvent::Hide:
        view_.keyboardPan().stop();
        editor.disarm();
        editor.interrupted(true);
        pressed_ = false;
        cancel();
        leave(cursorPane_);
        break;
    case QEvent::Show: case QEvent::WindowActivate: editor.interrupted(false); break;
    case QEvent::UngrabMouse: pressed_ = false; cancel(); break;
    case QEvent::NativeGesture: interruptGesture(); break;
    case QEvent::KeyPress: return keyPress(*static_cast<QKeyEvent*>(e));
    default: break;
    }
    return nativeGesture(e);
}

// The plot has the keyboard while this item or the chart body around it has active focus.
// An axis, a button, a text field or another window has it otherwise; a menu can be open
// without taking the scene's focus.
bool ChartInputRouter::ownsKeys() const {
    const auto* window = item_.window();
    const auto* focus = window ? window->activeFocusItem() : nullptr;
    return focus && focus != window->contentItem() && (focus == &item_ || focus->isAncestorOf(&item_)) &&
           !editor.ownsInput() && !QApplication::activePopupWidget() && !QApplication::activeModalWidget();
}

bool ChartInputRouter::viewKey(int key, Qt::KeyboardModifiers modifiers, bool autoRepeat) {
    if (view_.keyboardPan().press(key, modifiers, autoRepeat)) return true;
    if (key != Qt::Key_F || (modifiers & ~Qt::KeyboardModifiers(Qt::KeypadModifier)) || !ownsKeys() ||
        instrument::executionAxis(view_.session().symbol))
        return false;
    if (!autoRepeat) view_.commands().fitRecentCandles();
    return true;
}

bool ChartInputRouter::keyPress(QKeyEvent& key) {
    if (!item_.hasActiveFocus()) return false;
    if (intent_.state()==Intent::Idle && !drawings_.dragging() && !drawings_.ruler && !placing_)
        return editor.key(key);
    if (drawings_.dragging() && (key.key()==Qt::Key_Tab || key.key()==Qt::Key_Backtab)) return true;
    if (key.key()==Qt::Key_Escape) { cancel(); return true; }
    return false;
}

bool ChartInputRouter::beginTool(const QMouseEvent& event) {
    if (!canDraw() || !item_.boundingRect().contains(origin_)) return false;
    if (editor.levelArmed()) placing_=true;
    else if (event.modifiers()==Qt::ShiftModifier) {
        // A selected drawing keeps its handles and body. Anywhere else the pending edit is
        // accepted first, as for any new mark, so each stays its own undo step.
        if (editor.draftActive()) {
            if (drawings_.startDrag(origin_)) { drawings_.endDrag(true); return false; }
            drawings_.accept();
            editor.refresh();
        }
        editor.beginRuler(origin_);
    } else return false;
    item_.forceActiveFocus(Qt::MouseFocusReason);
    if (drawings_.magnet) point(origin_);
    return true;
}

void ChartInputRouter::mousePress(QMouseEvent* event) {
    if (!getViewState() || !isVisible() || event->button()!=Qt::LeftButton) {
        event->ignore();
        return;
    }
    cancel();
    origin_ = event->position();
    editor.pointer(true);
    drawings_.pressCamera = view_.flags().reseedPrice ? TimeAxisMapping{} : drawings_.camera;
    pressed_ = true;
    editor.press(origin_);
    if (beginTool(*event)) { event->accept(); return; }
    if (!view_.flags().reseedPrice && drawings_.startDrag(origin_)) {
        editor.clearAim();
        item_.forceActiveFocus(Qt::MouseFocusReason);
        editor.refresh();
        event->accept();
        return;
    }
    pressTimestamp_ = event->timestamp();
    elapsed_.start();
    intent_.begin({origin_.x(),origin_.y()},drawHoldMs,5);
    if (!drawings_.hidden) {
        drawings_.strokeStart = drawings_.snap;
        hold_.start(drawHoldMs);
    }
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
    // Hidden marks leave the usual pan threshold in force, however long the press lasts.
    const int held = drawings_.hidden ? 0 : int(std::min<quint64>(delta,drawHoldMs));
    const auto state = intent_.update({at.x(),at.y()},held);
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
    if (drawings_.hidden || !canDraw()) { cancel(); return; }
    if (drawings_.draft) { drawings_.accept(); editor.refresh(); }
    if (drawings_.preview.empty()) {
        item_.forceActiveFocus(Qt::MouseFocusReason);
        sample(origin_);
    }
    if (drawings_.preview.size()>1 || QLineF(origin_,at).length()>5)
        sample(drawings_.toPress(at));
}

void ChartInputRouter::mouseMove(QMouseEvent* event) {
    // A measurement or a drag chooses its target first: the guides stand on it.
    const auto at = event->position();
    if (drawings_.ruler) editor.moveRuler(at, origin_);
    else if (drawings_.dragging()) editor.dragTo(at);
    point(at);
    if (!drawings_.ruler && !drawings_.dragging()) {
        const auto before = intent_.state();
        advance(*event);
        if (drawings_.magnet && intent_.state() != before) point(at);
    }
    event->accept();
}

void ChartInputRouter::releaseStroke(const QMouseEvent& event) {
    const auto at=event.position();
    if (intent_.state()!=Intent::Pan) advance(event);
    if (intent_.state()==Intent::Draw) {
        editor.aim(at, Intent::Draw);
        drawings_.finishStroke();
        editor.sync(at.toPoint(),true);
    } else if (intent_.state()==Intent::Pending && !drawings_.hidden && canDraw()) {
        const bool changed=drawings_.edit(drawings_.hit(at));
        if (drawings_.draft) item_.forceActiveFocus(Qt::MouseFocusReason);
        if (changed) editor.sync(at.toPoint(),true);
    }
}

void ChartInputRouter::mouseRelease(QMouseEvent* event) {
    if (event->button()!=Qt::LeftButton) return;
    const auto at=event->position();
    if (drawings_.ruler) editor.placeRuler(at, origin_, canDraw());
    else if (placing_)
        editor.placeLevel(at, canDraw() && item_.boundingRect().contains(at) && QLineF(origin_,at).length()<=5);
    else if (drawings_.dragging()) {
        editor.dragTo(at);
        editor.completeDrag(at.toPoint());
    } else releaseStroke(*event);
    pressed_ = false;
    if (cursor_ && drawings_.magnet) cursor_ = at;
    cancel();
    event->accept();
}
} // namespace chart

void chart::ChartInputRouter::wheel(QWheelEvent *event) {
  if (!getViewState() || !isVisible() || !getViewState()->isTimeWindowValid()) {
    event->ignore();
    return;
  }
  interruptGesture();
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
