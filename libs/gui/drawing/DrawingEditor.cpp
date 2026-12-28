#include "drawing/DrawingEditor.hpp"
#include "drawing/CandleMagnet.hpp"
#include "chart/core/Crosshair.hpp"
#include "drawing/DrawingStudyFeed.hpp"
#include "models/ChartInstrument.hpp"
#include "chart/core/ChartViewController.hpp"
#include <QKeyEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QPainterPath>
#include <cmath>

namespace chart {
QRect drawingPickerRect(const Drawing& d,const TimeAxisMapping& camera,QSize size,QPoint at,QRect current,const StudyResult* study) {
    const double scale=std::min({1.,(size.width()-12)/300.,(size.height()-12)/136.});
    if (scale<=0) return {};
    const QRect area(QPoint(6,6),size-QSize(12,12));
    const int w=qRound(300*scale), h=qRound(136*scale);
    int x=at.x()+12,y=at.y()+12;
    if (x+w>area.right()+1) x=at.x()-12-w;
    if (d.a.y()<d.z.y() || y+h>area.bottom()+1) y=at.y()-12-h;
    if (y<6) y=at.y()+12;
    QRect preferred(std::clamp(x,6,area.right()-w+1),std::clamp(y,6,area.bottom()-h+1),w,h);
    if (current.size()==preferred.size() && area.contains(current)) preferred=current;
    QPainterPath path;
    if (d.tool==DrawingTool::Range) {
        // Keep the inspector off the range label: same placement policy, at the label's usual size.
        const auto a=projectDrawing(camera,d.a), z=projectDrawing(camera,d.z);
        const QSizeF label(232,72);
        const auto spot=placeRangeLabel({std::min(a.x(),z.x()),std::min(a.y(),z.y()),std::max(a.x(),z.x()),
                                         std::max(a.y(),z.y())},label.width(),label.height(),
                                        {0,0,double(size.width()),double(size.height())});
        path.addRect(QRectF(QPointF(spot.x,spot.y),label));
    }
    if (d.tool==DrawingTool::Level) {
        const double y=camera.priceToScreenY(d.a.y());
        path.moveTo(0,y);
        path.lineTo(size.width(),y);
    }
    for (size_t i=1;i<d.segments.size();i+=2) {
        path.moveTo(projectDrawing(camera,d.segments[i-1]));
        path.lineTo(projectDrawing(camera,d.segments[i]));
    }
    if (isStudy(d.tool)) {
        auto guide=[&](double t) {
            const double x=camera.timeToScreenX(t);
            path.moveTo(x,0); path.lineTo(x,size.height());
        };
        guide(d.a.x());
        if (d.tool==DrawingTool::Profile) guide(d.z.x());
    }
    if (study && !study->curve.empty()) {
        if (study->pointCount()==1) path.addEllipse(projectDrawing(camera,study->curve.front()),3,3);
        path.moveTo(projectDrawing(camera,study->curve.front()));
        for (size_t i=1;i<study->pointCount();++i) path.lineTo(projectDrawing(camera,study->point(i)));
    }
    QPainterPath histogram;
    if (study) for (const auto& r:study->bins)
        histogram.addRect(QRectF(projectDrawing(camera,r.topLeft()),projectDrawing(camera,r.bottomRight())).normalized());
    QList<QRect> handles;
    const auto hnd=drawingHandles(d,camera);
    auto bounds=path.boundingRect().united(histogram.boundingRect()).adjusted(-3,-3,3,3);
    for (int i=0;i<hnd.count;++i) {
        handles.append(QRect(hnd.points[i].toPoint()-QPoint(9,9),QSize(19,19)));
        bounds |= handles.last();
    }
    const auto avoid=bounds.intersected(QRectF(area)).toAlignedRect().adjusted(-6,-6,6,6);
    QPainterPathStroker pen;
    pen.setWidth(6);
    const auto stroke=pen.createStroke(path);
    const bool closed=!isStudy(d.tool) && d.tool!=DrawingTool::Line && d.tool!=DrawingTool::Ink;
    preferred.moveTopLeft(sketch::pickerPosition(area,preferred,avoid,handles,{},[&](QRect r) {
        return (closed && bounds.intersects(r)) || stroke.intersects(r) || histogram.intersects(r);
    }));
    return preferred;
}

DrawingEditor::DrawingEditor(QQuickItem& item,DrawingMailbox& box,ChartViewController* view)
    : item_(item),box_(box),view_(view) {
    if (view_) feed_=new DrawingStudyFeed(this,box_,*view_,[this] {
        if (box_.draft && isStudy(box_.draft->tool)) {
            checkInterior_=true;
            emit changed();
        }
        item_.update();
    });
    timer_.setInterval(32);
    connect(&timer_,&QTimer::timeout,this,&DrawingEditor::tick);
    // Candle updates arrive in bursts. Placed ranges are measured again at most every 150 ms.
    rangeTimer_.setSingleShot(true);
    rangeTimer_.setInterval(150);
    connect(&rangeTimer_,&QTimer::timeout,this,&DrawingEditor::measureRanges);
    const auto stale=[this] { if (!box_.ranges.empty() && !rangeTimer_.isActive()) rangeTimer_.start(); };
    connect(this,&DrawingEditor::rangeInputsChanged,this,stale);
    if (view_) {
        connect(view_,&ChartViewController::candlesChanged,this,stale);
        connect(view_,&ChartViewController::timeframeChanged,this,stale);
    }
}

void DrawingEditor::setInstrumentTick(double tick) {
    if (!(tick>0) || !std::isfinite(tick)) tick=0;
    if (tick==box_.instrumentTick) return;
    box_.instrumentTick=tick;
    ++box_.revision;
    item_.update();
    emit rangeInputsChanged();
}

RangeStats DrawingEditor::measure(QPointF a,QPointF z,int64_t& budget) {
    RangeInput in{a.x(),a.y(),z.x(),z.y(),box_.instrumentTick};
    rangeBars_.clear();
    const auto* source=view_ ? view_->priceFitter().candleSource() : nullptr;
    const double lo=std::min(a.x(),z.x()), hi=std::max(a.x(),z.x());
    // The same series the chart draws. Without visible candles the label says bars n/a.
    if (source && source->available() && !candleSymbol_.isEmpty() && view_->session().symbol==candleSymbol_) {
        const auto tf=view_->session().timeframeMs;
        const auto dash=candleSymbol_.indexOf('-');
        box_.volumeUnit=!instrument::candlesOnly(candleSymbol_) && dash>0 && dash<=12
            ? candleSymbol_.left(dash).toStdString() : std::string();
        if (tf>=1000 && rangeQueryAllowed(lo,hi,tf,budget)) {
            in.timeframeMs=tf;
            in.sessions=instrument::candlesOnly(candleSymbol_);
            in.oldestMs=source->oldestTimeMs(candleSymbol_,tf);
            CandleBar newest;
            if (source->newestBar(candleSymbol_,tf,newest)) in.newestMs=newest.timeStartMs;
            // The source filters by bar start. Begin early enough for the bar under the left edge.
            const auto first=in.sessions ? int64_t(lo)-2*tf : int64_t(std::floor(lo/double(tf)))*tf;
            // A vertical range on a bar open still touches that candle. The buffer rejects
            // equal bounds. Widen just the query by 1 ms and keep the original measurement.
            source->visibleBars(candleSymbol_,tf,first,std::max(first+1,int64_t(hi)),rangeBars_);
            budget-=std::min<int64_t>(budget,int64_t(rangeBars_.size()));
        }
    }
    return measureRange(in,rangeBars_);
}

RangeStats DrawingEditor::rangeStats(QPointF start,QPointF end) {
    int64_t budget=kRangeMaxBars;
    return measure(start,end,budget);
}

void DrawingEditor::measureRanges() {
    rangeTimer_.stop();
    decltype(box_.ranges) next;
    if (!box_.hidden) {
        int64_t budget=4*kRangeMaxBars;
        const auto add=[&](const Drawing& d) {
            if (d.tool==DrawingTool::Range) next.emplace(d.id,measure(d.a,d.z,budget));
        };
        if (box_.active) for (const auto& d:*box_.active)
            if (!box_.draft || d.id!=box_.draft->id) add(d);
        if (box_.draft) add(*box_.draft);
    }
    if (next==box_.ranges) return;
    box_.ranges=std::move(next);
    ++box_.revision;
    item_.update();
    if (box_.draft && box_.draft->tool==DrawingTool::Range && !box_.dragging()) emit changed();
}

void DrawingEditor::bindFlowSource(IGridDataSource& source) {
    if (feed_) feed_->bind(source);
}

void DrawingEditor::pause() {
    countdown_.pause(box_.hidden || hover_ || inactive_ || pointer_);
    elapsed_.restart();
}

void DrawingEditor::hover(bool on) { hover_=on; pause(); }
void DrawingEditor::interrupted(bool inactive) { inactive_=inactive; pause(); }
void DrawingEditor::pointer(bool down) { pointer_=down; pause(); }

static unsigned coveredHandles(const DrawingMailbox& box,QRect panel) {
    const auto handles=drawingHandles(*box.draft,box.camera);
    const auto padded=panel.adjusted(-9,-9,9,9);
    unsigned mask=0;
    for (int i=0;i<handles.count;++i)
        if (padded.contains(handles.points[i].toPoint())) mask|=1u<<i;
    return mask;
}

void DrawingEditor::position() {
    if (!box_.draft || box_.dragging() || !box_.camera.valid || hover_) return;
    const auto size=item_.size().toSize();
    // Live camera movement alone must not re-stroke the path or chase the pointer.
    const auto covered=coveredHandles(box_,panel_);
    const bool obstruction=covered & ~coveredHandles_;
    coveredHandles_=covered;
    if (size==size_ && !obstruction && !checkInterior_) return;
    const auto current=checkInterior_ && size==size_ ? panel_ : QRect{};
    checkInterior_=false;
    size_=size;
    const auto rect=drawingPickerRect(*box_.draft,box_.camera,size,anchor_,current,box_.study(*box_.draft));
    coveredHandles_=coveredHandles(box_,rect);
    if (panel_!=rect) { panel_=rect; emit panelChanged(); }
}

void DrawingEditor::tick() {
    if (!draftActive() || box_.draft->id!=timedId_) return;
    position();
    if (box_.editing) return;
    const int elapsed=int(elapsed_.restart());
    const auto* window=item_.window();
    if (!item_.isVisible() || (window && (!window->isVisible() || !window->isActive()))) return;
    advanceTime(elapsed);
}

void DrawingEditor::advanceTime(int elapsed) {
    if (!draftActive() || box_.editing || box_.draft->id!=timedId_) return;
    if (countdown_.advance(elapsed)) {
        box_.accept();
        refresh();
    } else if (!hover_ && !inactive_ && !pointer_) emit clockChanged();
}

void DrawingEditor::sync(QPoint at,bool reset) {
    if (reset) {
        timer_.stop();
        const auto previous=timedId_;
        timedId_=box_.draft ? box_.draft->id : 0;
        if (previous && timedId_ && previous!=timedId_) emit draftReplaced();
        countdown_.begin(6000);
        hover_=false;
        pause();
        if (timedId_) timer_.start();
    }
    size_={};
    anchor_=at;
    position();
    refresh();
}

void DrawingEditor::refresh() {
    if (feed_) feed_->reconcile();
    measureRanges();
    if (!box_.draft) {
        timedId_=0;
        timer_.stop();
        hover_=false;
    }
    item_.update();
    emit changed();
    emit clockChanged();
}

static auto choicesFor(const Drawing& d,int favorites) {
    auto choices=d.source->options;
    std::stable_partition(choices.begin(),choices.end(),[&](auto t){return favorites & (1<<int(t));});
    return choices;
}

QVariantMap DrawingEditor::state() const {
    if (!draftActive() || box_.dragging()) return {};
    const auto& d=*box_.draft;
    QVariantList options;
    for (auto t : choicesFor(d,favorites_)) options.append(int(t));
    const double delta=d.z.y()-d.a.y();
    const double seconds=std::abs(d.z.x()-d.a.x())/1000;
    QString span=seconds>=3600 ? QString::number(seconds/3600,'g',4)+"h" :
                 seconds>=60 ? QString::number(seconds/60,'g',4)+"m" : QString::number(seconds,'g',4)+"s";
    QVariantMap state{{"open",true},{"editing",box_.editing},{"tool",int(d.tool)},{"options",options},
            {"magnet",d.magnet},{"favorites",favorites_},{"color",d.color},{"heavy",d.heavy},{"locked",d.locked},{"dashed",d.dashed},
            {"move",QString::number(delta,'g',5)},{"percent",d.a.y() ? QString::number(100*delta/d.a.y(),'f',2)+"%" : "—"},
            {"span",span},{"position",isPosition(d.tool)}};
    if (d.tool==DrawingTool::Level) {
        char text[crosshair::kTextCap];
        crosshair::formatPrice(d.a.y(),d.levelStep,box_.unit,text);
        state["level"]=QString::fromLatin1(text);
    }
    if (d.tool==DrawingTool::Range) {
        const auto stats=box_.ranges.find(d.id);
        QString text="Date and price range";
        if (stats!=box_.ranges.end()) {
            const auto label=formatRange(stats->second,box_.unit,box_.instrumentTick,box_.volumeUnit);
            text=QString::fromLatin1(label.line[0])+"\n"+QString::fromLatin1(label.line[1])+"    "+
                 QString::fromLatin1(label.line[2]);
        }
        state["range"]=text;
    }
    if (isPosition(d.tool)) {
        state["entry"]=QString::number(d.a.y(),'g',10);
        state["target"]=QString::number(d.z.y(),'g',10);
        state["stop"]=QString::number(d.stop().y(),'g',10);
        state["risk"]=QString::number(d.position->risk,'g',6);
        state["ratio"]=QString::number(d.position->reward/d.position->risk,'f',2);
    }
    if (isStudy(d.tool)) {
        const auto* result=box_.study(d);
        state["study"]=true;
        state["result"]=result ? result->message : "Flow unavailable";
        const auto tf=std::max(1000.,box_.camera.appendMs);
        state["interval"]=tf>=60000 ? QString::number(tf/60000)+"m" : QString::number(tf/1000)+"s";
    }
    return state;
}

void DrawingEditor::choose(DrawingTool tool) {
    auto& d=*box_.draft;
    if (tool==d.tool) return;
    const bool magnet=d.magnet;
    d.choose(tool);
    if (magnet && !d.magnet) emit magnetResult("Magnet off · Tool changed");
    coveredHandles_=0;
    checkInterior_=isPosition(d.tool) || isStudy(d.tool);
    if (!box_.editing) { countdown_.begin(6000); pause(); }
}

void DrawingEditor::snap(std::optional<int> handle) {
    const auto book=box_.symbols.find(candleSymbol_);
    auto result=SnapResult::Unavailable;
    if (view_ && !view_->flags().reseedPrice && view_->session().symbol==candleSymbol_ &&
        book!=box_.symbols.end() && &book->second==box_.book &&
        view_->session().timeframeMs==box_.camera.appendMs) {
        result=snapDrawing(*box_.draft,handle,box_.camera,candleSymbol_,view_->priceFitter().candleSource());
    }
    switch (result) {
    case SnapResult::Unavailable: emit magnetResult("Magnet on · Candles unavailable"); break;
    case SnapResult::Miss: emit magnetResult("Magnet on · No candle point within 10 px"); break;
    case SnapResult::Collapse: emit magnetResult("Magnet on · Snap would collapse drawing"); break;
    case SnapResult::One: emit magnetResult("Snapped one point to a candle"); break;
    case SnapResult::Both: emit magnetResult("Snapped both points to candles"); break;
    }
}

void DrawingEditor::completeDrag(QPoint at) {
    const auto handle=box_.endDrag(false);
    if (handle && box_.draft->magnet) snap(handle);
    sync(at,false);
}

QVariantMap DrawingEditor::tools() const {
    const auto* book=box_.book;
    return {{"symbol",view_ ? view_->session().symbol : QString{}},
            {"hidden",box_.hidden},{"armed",armed_},{"unlocked",int(box_.unlockedCount())},
            {"undo",!box_.hidden && (box_.draft || (book && book->cursor))},
            {"redo",!box_.hidden && !box_.draft && book && book->cursor<book->history.size()}};
}

void DrawingEditor::disarm() {
    if (!armed_) return;
    armed_=false;
    emit changed();
}

bool DrawingEditor::toolCommand(const QString& command) {
    if (command=="visibility") {
        box_.hidden=!box_.hidden;
        pause();
        ++box_.revision;
    } else if (box_.hidden) return false;
    else if (command=="level") {
        box_.accept();
        armed_=!armed_;
        return true;
    } else if (command=="clear") box_.clearUnlocked();
    else if (command=="undo") box_.undo();
    else if (command=="redo") box_.redo();
    else return false;
    armed_=false;
    return true;
}

void DrawingEditor::invoke(const QString& command,int value) {
    if (box_.dragging() || box_.ruler) return;
    if (toolCommand(command)) {
        item_.forceActiveFocus(Qt::MouseFocusReason);
        refresh();
        return;
    }
    if (!draftActive()) return;
    auto& d=*box_.draft;
    if (command=="accept") box_.accept();
    else if (command=="cancel") box_.discard();
    else if (command=="lock") d.locked=!d.locked;
    else if (command=="favorite") favorites_^=1<<int(d.tool);
    else if (d.locked) return;
    else if (command=="magnet" && d.tool!=DrawingTool::Level && d.tool!=DrawingTool::Range && d.tool!=DrawingTool::Ink && !isPosition(d.tool) && !isStudy(d.tool)) {
        d.magnet=!d.magnet;
        if (d.magnet) snap({});
        else emit magnetResult("Magnet off · Points unchanged");
    }
    else if (command=="remove") box_.remove();
    else if (command=="weight") d.heavy=!d.heavy;
    else if (command=="dash") d.dashed=!d.dashed;
    else if (command=="color" && value>=0 && value<6) d.color=value;
    else if (command=="choose" && value>=0 && value<=int(DrawingTool::Profile)) choose(DrawingTool(value));
    else return;
    ++box_.revision;
    item_.forceActiveFocus(Qt::MouseFocusReason);
    refresh();
}

bool DrawingEditor::key(QKeyEvent& event) {
    if (box_.hidden || box_.dragging() || box_.ruler) return false;
    if (armed_ && event.key()==Qt::Key_Escape) { disarm(); return true; }
    if (event.matches(QKeySequence::Undo) || event.matches(QKeySequence::Redo)) {
        disarm();
        const bool done=event.matches(QKeySequence::Undo) ? box_.undo() : box_.redo();
        if (done) refresh();
        return done;
    }
    if (!box_.draft || (event.modifiers() & (Qt::ControlModifier|Qt::MetaModifier|Qt::AltModifier))) return false;
    switch (event.key()) {
    case Qt::Key_Return: case Qt::Key_Enter: invoke("accept"); break;
    case Qt::Key_Escape: invoke("cancel"); break;
    case Qt::Key_Delete: case Qt::Key_Backspace: invoke("remove"); break;
    case Qt::Key_Tab: case Qt::Key_Backtab: {
        const auto& d=*box_.draft;
        const auto choices=choicesFor(d,favorites_);
        const int n=int(choices.size());
        const int i=int(std::find(choices.begin(),choices.end(),d.tool)-choices.begin());
        const int dir=event.key()==Qt::Key_Backtab || event.modifiers().testFlag(Qt::ShiftModifier) ? -1 : 1;
        invoke("choose",int(choices[(i+dir+n)%n]));
        break;
    }
    default: return false;
    }
    return true;
}
}
