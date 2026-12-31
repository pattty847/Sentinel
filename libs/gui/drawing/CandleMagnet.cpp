// The pointer magnet: which candle price a point takes, and the gestures that take it. A target
// is chosen when the pointer moves. A pressed pointer that stays still keeps the one it was
// shown, so a release places exactly that, whatever the live candle did meanwhile.
#include "drawing/CandleMagnet.hpp"
#include "drawing/DrawingEditor.hpp"
#include "chart/core/CandleInterval.hpp"
#include "chart/core/CandleReadout.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/FootprintLod.hpp"
#include <QLineF>
#include <QQuickItem>
#include <algorithm>
#include <cmath>
#include <limits>

namespace chart {
constexpr double kClickPx = 5;

// US calendar periods can span the autumn clock change. A month has up to 31 days.
static int64_t longestBar(int64_t tf) {
    constexpr int64_t hour = 3600000, day = 24 * hour;
    if (tf == 30 * day) return 31 * day + hour;
    if (tf == day || tf == 7 * day) return tf + hour;
    return tf;
}

static bool eligible(const TimeAxisMapping& m) {
    return m.valid && m.appendMs>=1 && m.appendMs<=2592000000LL &&
           std::trunc(m.appendMs)==m.appendMs &&
           m.tickSize>0 && m.srcRect.isValid() && m.drawRect.isValid() &&
           m.cellW>0 && m.dpr>0 && std::isfinite(m.cellW*m.dpr) && m.cellW*m.dpr>=1;
}

// A pointer held at the plot's edge can project a hair outside it.
static bool visible(QPointF p,const TimeAxisMapping& m) {
    return p.x()>=0 && p.x()<double(std::numeric_limits<int64_t>::max())-m.appendMs &&
           std::isfinite(p.y()) && m.drawRect.adjusted(-.01,-.01,.01,.01).contains(projectDrawing(m,p));
}

std::optional<QPointF> candleTarget(QPointF p,const TimeAxisMapping& m,const CandleBar& bar,double reachPx) {
    if (!eligible(m) || !visible(p,m) || bar.timeStartMs<0 ||
        p.x()<bar.timeStartMs || p.x()>=bar.timeEndMs ||
        bar.timeEndMs-bar.timeStartMs>longestBar(int64_t(m.appendMs)) ||
        !std::isfinite(bar.volume) || bar.volume<0 || !drawsCandle(int64_t(m.appendMs),bar.volume) ||
        !(bar.low>0 && bar.high>=bar.low && std::isfinite(bar.high) &&
          bar.open>=bar.low && bar.open<=bar.high && bar.close>=bar.low && bar.close<=bar.high)) return {};
    // A shortened session can be too narrow for a wick of its own.
    if (!((m.timeToScreenX(double(bar.timeEndMs))-m.timeToScreenX(double(bar.timeStartMs)))*m.dpr>=1-1e-6)) return {};
    const double middle=bar.timeStartMs+(bar.timeEndMs-bar.timeStartMs)*.5, y=m.priceToScreenY(p.y());
    double best=reachPx+1e-6;
    std::optional<QPointF> target;
    for (double price : {bar.high,bar.low,bar.open,bar.close}) {
        const auto screen=projectDrawing(m,{middle,price});
        const double distance=std::abs(screen.y()-y);
        if (distance<best && m.drawRect.contains(screen)) {
            best=distance;
            target=QPointF(middle,price);
        }
    }
    return target;
}

// The candles on screen are the ones the camera, the symbol and the source agree on.
bool DrawingEditor::magnetReady() const {
    if (!box_.magnet || !view_ || !box_.camera.valid || candleSymbol_.isEmpty() || view_->flags().reseedPrice ||
        view_->session().symbol!=candleSymbol_ || double(view_->session().timeframeMs)!=box_.camera.appendMs) return false;
    const auto book=box_.symbols.find(candleSymbol_);
    const auto* source=view_->priceFitter().candleSource();
    return book!=box_.symbols.end() && &book->second==box_.book && source && source->available();
}

std::optional<QPointF> DrawingEditor::candlePoint(QPointF at) {
    if (!magnetReady()) return {};
    const auto& m=box_.camera;
    const auto p=drawingWorld(m,at);
    const auto bar=candle_readout::guideCandle(view_->priceFitter().candleSource(),candleSymbol_,
                                               view_->session().timeframeMs,p.x(),magnetBars_);
    if (!bar) return {};
    // Beside footprint cells the wick is off the midpoint a drawing stores.
    struct { double drawnMinPrice, drawnMaxPrice; } drawn{m.viewMinPrice,m.viewMaxPrice};
    if (box_.spines && box_.spines->covers(drawn,double(bar->timeStartMs))) return {};
    return candleTarget(p,m,*bar,box_.magnetStrong ? kStrongReachPx : kWeakReachPx);
}

void DrawingEditor::show(std::optional<QPointF> target) {
    const bool paused=box_.magnet && box_.spines;
    if (paused!=paused_) {
        paused_=paused;
        emit toolsChanged();
    }
    if (box_.snap==target) return;
    box_.snap=target;
    ++box_.revision;
    item_.update();
}

void DrawingEditor::clearAim() {
    aimed_.reset();
    show({});
}

// A target belongs to the series it was read from. When that series goes, the gesture goes on
// from the free pointer. A start that was already placed keeps its time and price.
void DrawingEditor::checkAim() {
    const bool held=box_.snap || box_.strokeStart || (box_.ruler && box_.ruler->snapped);
    if (!held || magnetReady()) return;
    box_.strokeStart.reset();
    if (auto& ruler=box_.ruler) {
        ruler->snapped.reset();
        ruler->stats=rangeStats(ruler->startWorld,ruler->end(box_.camera));
    }
    if (box_.dragging() && aimed_) box_.dragTo(*aimed_);
    ++box_.revision;
    show({});
    item_.update();
}

void DrawingEditor::aim(QPointF at,sketch::Intent::State press) {
    checkAim();
    if (!box_.magnet) return;
    if (press==sketch::Intent::Pan) return clearAim();
    if (box_.ruler || box_.dragging()) return; // moveRuler and dragTo choose their own
    if (pointer_ && aimed_==at) return;
    aimed_=at;
    show(candlePoint(at));
}

void DrawingEditor::guide(crosshair::Pointer& pointer,sketch::Intent::State press) {
    aim({pointer.x,pointer.y},press);
    const bool placing=box_.ruler || box_.dragging() || armed_ || press==sketch::Intent::Draw;
    if (!placing || !box_.snap) return;
    pointer.price=box_.snap->y();
    const double x=box_.camera.timeToScreenX(box_.snap->x());
    if (x>=0 && x<item_.width()) pointer.x=x;
}

void DrawingEditor::press(QPointF at) {
    aimed_.reset();
    aim(at,sketch::Intent::Pending);
}

void DrawingEditor::beginRuler(QPointF at) {
    const auto start=box_.magnet ? box_.snap : std::nullopt;
    box_.ruler=DrawingMailbox::Ruler{start.value_or(drawingWorld(box_.camera,at)),at,{},start,start.has_value()};
    moveRuler(at,at);
}

void DrawingEditor::moveRuler(QPointF at,QPointF press) {
    checkAim();
    auto& ruler=*box_.ruler;
    const auto bounds=item_.boundingRect();
    at={std::clamp(at.x(),bounds.left(),bounds.right()),std::clamp(at.y(),bounds.top(),bounds.bottom())};
    if (!box_.magnet) ruler.pointer=at;
    else if (at!=ruler.pointer) {
        ruler.pointer=at;
        // A click measures nothing: until the raw pointer has left it, the end stays on the start.
        if (QLineF(press,at).length()<=kClickPx)
            ruler.snapped=ruler.anchored ? std::optional(ruler.startWorld) : std::nullopt;
        else {
            ruler.snapped=candlePoint(at);
            if (ruler.snapped==ruler.startWorld) ruler.snapped.reset();
        }
    }
    ruler.stats=rangeStats(ruler.startWorld,ruler.end(box_.camera));
    ++box_.revision;
    if (box_.magnet) show(ruler.snapped);
    item_.update();
}

// Release keeps the range as a drawing of this symbol, one undo step. While marks are
// hidden it stays a measurement and leaves nothing behind.
void DrawingEditor::placeRuler(QPointF at,QPointF press,bool allowed) {
    moveRuler(at,press);
    const auto ruler=*box_.ruler;
    if (!allowed || QLineF(press,ruler.pointer).length()<=kClickPx) return;
    if (box_.placeRange(ruler.startWorld,ruler.end(box_.camera))) refresh();
}

void DrawingEditor::placeLevel(QPointF at,bool allowed) {
    aim(at,sketch::Intent::Idle);
    if (allowed) box_.placeLevel(box_.snap ? box_.snap->y() : box_.camera.screenYToPrice(at.y()));
    refresh();
}

// The corner takes the candle price, not the pointer: a handle can be held off its centre.
void DrawingEditor::dragTo(QPointF at) {
    checkAim();
    if (box_.magnet && aimed_==at) return;
    aimed_=at;
    box_.dragTo(at);
    std::optional<QPointF> target;
    if (const auto corner=box_.magnet ? box_.movedCorner() : std::nullopt) {
        target=candlePoint(projectDrawing(box_.camera,*corner));
        if (target && !box_.moveCorner(*target)) target.reset();
    }
    show(target);
    if (box_.draft && box_.draft->tool==DrawingTool::Range) measureRanges();
    item_.update();
}

// A target shown so far was chosen with the old reach: it goes, and a still pointer looks again.
void DrawingEditor::setMagnet(bool on,bool strong) {
    if (box_.magnet==on && box_.magnetStrong==strong) return;
    box_.magnet=on;
    box_.magnetStrong=strong;
    if (!on) box_.strokeStart.reset();
    clearAim();
    emit toolsChanged();
    emit aimStale();
}

void DrawingEditor::setCandleSymbol(const QString& symbol) {
    if (symbol==candleSymbol_) return;
    candleSymbol_=symbol;
    checkAim();
    emit rangeInputsChanged();
    emit toolsChanged();
    if (box_.magnet) emit aimStale();
}
}
