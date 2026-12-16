#include "drawing/DrawingEditor.hpp"
#include <QKeyEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QPainterPath>
#include <cmath>

namespace chart {
QRect drawingPickerRect(const Drawing& d,const TimeAxisMapping& camera,QSize size,QPoint at) {
    const double scale=std::min({1.,(size.width()-12)/300.,(size.height()-12)/136.});
    if (scale<=0) return {};
    const QRect area(QPoint(6,6),size-QSize(12,12));
    const int w=qRound(300*scale), h=qRound(136*scale);
    int x=at.x()+12,y=at.y()+12;
    if (x+w>area.right()+1) x=at.x()-12-w;
    if (d.a.y()<d.z.y() || y+h>area.bottom()+1) y=at.y()-12-h;
    if (y<6) y=at.y()+12;
    QRect preferred(std::clamp(x,6,area.right()-w+1),std::clamp(y,6,area.bottom()-h+1),w,h);
    QPainterPath path;
    for (size_t i=1;i<d.segments.size();i+=2) {
        path.moveTo(projectDrawing(camera,d.segments[i-1]));
        path.lineTo(projectDrawing(camera,d.segments[i]));
    }
    QList<QRect> handles;
    const auto hnd=drawingHandles(d,camera);
    auto bounds=path.boundingRect().adjusted(-3,-3,3,3);
    for (int i=0;i<hnd.count;++i) {
        handles.append(QRect(hnd.points[i].toPoint()-QPoint(9,9),QSize(19,19)));
        bounds |= handles.last();
    }
    const auto avoid=bounds.intersected(QRectF(area)).toAlignedRect().adjusted(-6,-6,6,6);
    QPainterPathStroker pen;
    pen.setWidth(6);
    const auto stroke=pen.createStroke(path);
    const bool closed=d.tool!=DrawingTool::Line && d.tool!=DrawingTool::Ink;
    preferred.moveTopLeft(sketch::pickerPosition(area,preferred,avoid,handles,{},[&](QRect r) {
        return (closed && bounds.intersects(r)) || stroke.intersects(r);
    }));
    return preferred;
}

DrawingEditor::DrawingEditor(QQuickItem& item,DrawingMailbox& box) : item_(item),box_(box) {
    timer_.setInterval(32);
    connect(&timer_,&QTimer::timeout,this,&DrawingEditor::tick);
}

void DrawingEditor::pause() {
    countdown_.pause(hover_ || inactive_ || pointer_);
    elapsed_.restart();
}

void DrawingEditor::hover(bool on) { hover_=on; pause(); }
void DrawingEditor::interrupted(bool inactive) { inactive_=inactive; pause(); }
void DrawingEditor::pointer(bool down) { pointer_=down; pause(); }

void DrawingEditor::position() {
    if (!box_.draft || box_.dragging() || !box_.camera.valid) return;
    const auto size=item_.size().toSize();
    const auto a=projectDrawing(box_.camera,box_.draft->a), z=projectDrawing(box_.camera,box_.draft->z);
    if (size==size_ && (hover_ || (lastA_==a && lastZ_==z))) return;
    lastA_=a; lastZ_=z; size_=size;
    const auto rect=drawingPickerRect(*box_.draft,box_.camera,size,anchor_);
    if (panel_!=rect) { panel_=rect; emit panelChanged(); }
}

void DrawingEditor::tick() {
    if (!box_.draft || box_.draft->id!=timedId_) return;
    position();
    if (box_.editing) return;
    const int elapsed=int(elapsed_.restart());
    if (!item_.isVisible() || (item_.window() && !item_.window()->isActive())) return;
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
    resized_=!reset;
    if (reset) {
        timer_.stop();
        timedId_=box_.draft ? box_.draft->id : 0;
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
    return {{"open",true},{"editing",box_.editing},{"tool",int(d.tool)},{"options",options},
            {"favorites",favorites_},{"color",d.color},{"heavy",d.heavy},{"locked",d.locked},{"dashed",d.dashed},
            {"move",QString::number(delta,'g',5)},{"percent",d.a.y() ? QString::number(100*delta/d.a.y(),'f',2)+"%" : "—"},
            {"span",span}};
}

void DrawingEditor::choose(DrawingTool tool) {
    auto& d=*box_.draft;
    if (tool==d.tool) return;
    d.choose(tool,box_.editing || resized_);
    lastA_=projectDrawing(box_.camera,d.a);
    lastZ_=projectDrawing(box_.camera,d.z);
    if (!box_.editing) { countdown_.begin(6000); pause(); }
}

void DrawingEditor::invoke(const QString& command,int value) {
    if (!box_.draft || box_.dragging()) return;
    auto& d=*box_.draft;
    if (command=="accept") box_.accept();
    else if (command=="cancel") box_.discard();
    else if (command=="lock") d.locked=!d.locked;
    else if (command=="favorite") favorites_^=1<<int(d.tool);
    else if (d.locked) return;
    else if (command=="remove") box_.remove();
    else if (command=="weight") d.heavy=!d.heavy;
    else if (command=="dash") d.dashed=!d.dashed;
    else if (command=="color" && value>=0 && value<6) d.color=value;
    else if (command=="choose" && value>=0 && value<6) choose(DrawingTool(value));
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
