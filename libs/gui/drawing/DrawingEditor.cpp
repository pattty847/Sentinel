#include "drawing/DrawingEditor.hpp"
#include "drawing/CandleMagnet.hpp"
#include "drawing/DrawingStudyFeed.hpp"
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
}

void DrawingEditor::bindFlowSource(IGridDataSource& source) {
    if (feed_) feed_->bind(source);
}

void DrawingEditor::pause() {
    countdown_.pause(hover_ || inactive_ || pointer_);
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
    if (!box_.draft || box_.draft->id!=timedId_) return;
    position();
    if (box_.editing) return;
    const int elapsed=int(elapsed_.restart());
    const auto* window=item_.window();
    if (!item_.isVisible() || (window && (!window->isVisible() || !window->isActive()))) return;
    advanceTime(elapsed);
}

void DrawingEditor::advanceTime(int elapsed) {
    if (!box_.draft || box_.editing || box_.draft->id!=timedId_) return;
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
    if (!box_.draft || box_.dragging()) return {};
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

void DrawingEditor::invoke(const QString& command,int value) {
    if (!box_.draft || box_.dragging()) return;
    auto& d=*box_.draft;
    if (command=="accept") box_.accept();
    else if (command=="cancel") box_.discard();
    else if (command=="lock") d.locked=!d.locked;
    else if (command=="favorite") favorites_^=1<<int(d.tool);
    else if (d.locked) return;
    else if (command=="magnet" && d.tool!=DrawingTool::Ink && !isPosition(d.tool) && !isStudy(d.tool)) {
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
    if (box_.dragging()) return false;
    if (event.matches(QKeySequence::Undo) || event.matches(QKeySequence::Redo)) {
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
