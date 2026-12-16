#include "Board.hpp"
#include <QMenu>
#include <QMouseEvent>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

namespace sketch {
void Board::navigate(market::Window w) {
    if (!std::isfinite(w.start+w.end+w.high+w.low)) return;
    const double span=std::clamp(w.end-w.start,market::minute*3,market::minute*2880);
    w.start=std::clamp(w.start,market::time(market::oldest),market::time(market::latest)-span*.05);
    w.end=w.start+span;
    const double height=std::clamp(w.high-w.low,40.,30000.);
    w.low=std::clamp(w.low,100.,90000.);
    w.high=w.low+height;
    window_=w;
    if (autoFit) fit();
    invalidate();
    if (sheet_.preview() && !placing_ && !drag_) {
        anchor_=market::project(mapping(),sheet_.preview()->z).toPoint();
        anchor_=QPoint(std::clamp(anchor_.x(),0,plot().width()),std::clamp(anchor_.y(),0,plot().height()));
        positionPicker();
    }
}

void Board::zoom(QPointF at,double x,double y) {
    if (busy() || drag_) return;
    auto w=window_;
    auto center=market::world(mapping(),at);
    auto scale=[](double& lo,double& hi,double mid,double factor,double min,double max) {
        const double r=std::clamp((hi-lo)*factor,min,max)/(hi-lo);
        lo=mid+(lo-mid)*r; hi=mid+(hi-mid)*r;
    };
    scale(w.start,w.end,center.x(),x,market::minute*3,market::minute*2880);
    if (y!=1) {
        autoFit=false;
        scale(w.low,w.high,center.y(),y,40,30000);
    }
    navigate(w);
    if (changed) changed();
}

void Board::fit() {
    const int first=market::index(window_.start);
    auto b=market::bar(first,market::index(window_.end)-first+1);
    if (b.count) {
        const double pad=std::max(40.,(b.high-b.low)*.12);
        window_.low=b.low-pad;
        window_.high=b.high+pad;
        invalidate();
    }
}

void Board::panBy(QPointF offset) {
    const auto view=initial_.map(plot().size(),devicePixelRatioF(),interval_);
    const auto d=market::world(view,{})-market::world(view,offset);
    auto w=initial_;
    w.start+=d.x(); w.end+=d.x();
    w.low+=d.y(); w.high+=d.y();
    navigate(w);
}

void Board::setInterval(int minutes) {
    if (minutes<1 || minutes>60) return;
    cancel();
    interval_=minutes;
    navigate(window_);
}
void Board::setLayer(Layer layer) { layer_=layer; invalidate(); }
void Board::arm(std::optional<Form> tool) {
    acceptPreview();
    tool_=tool;
    hidden=false;
    sync();
}

void Board::wheelEvent(QWheelEvent* e) {
    const bool price=e->position().x()>=plot().width() || e->modifiers()&Qt::ShiftModifier;
    const bool time=e->position().y()>=plot().height();
    const QPoint delta=e->pixelDelta().isNull() ? e->angleDelta() : e->pixelDelta()*3;
    const double f=std::exp(-std::clamp(delta.y() ? delta.y() : delta.x(),-480,480)*.0016);
    zoom(e->position(),price ? 1 : f,time ? 1 : f);
    e->accept();
}

void Board::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->position().x()>=plot().width()) { autoFit=true; fit(); if (changed) changed(); }
    else if (e->position().y()>=plot().height()) navigate({});
    else mousePressEvent(e);
}

void Board::select(int i) {
    acceptPreview();
    if (i<0 || i>=int(sheet_.marks().size())) return;
    hidden=false;
    if (sheet_.marks()[i].hidden) sheet_.hide(i);
    sheet_.edit(i);
    const auto p=sheet_.preview()->a;
    if (!plot().contains(market::project(mapping(),p).toPoint())) {
        const double dx=(window_.end-window_.start)*.5, dy=(window_.high-window_.low)*.5;
        navigate({p.x()-dx,p.x()+dx,p.y()-dy,p.y()+dy});
    }
    const auto at=market::project(mapping(),p).toPoint();
    beginPreview(plot().contains(at) ? at : plot().center());
}

void Board::action(int i,bool duplicate) {
    acceptPreview();
    if (duplicate) sheet_.duplicate(i);
    else sheet_.hide(i);
    sync();
}

void Board::context(QPoint at) {
    if (placing_ || drag_) { escape(); return; }
    acceptPreview();
    const int i=hitAt(at);
    if (i<0) return;
    sheet_.edit(i);
    auto* menu=new QMenu(this);
    menu->setObjectName("drawingContext");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    auto& m=*sheet_.draft();
    const bool line=m.form==Form::Line || m.form==Form::Horizontal || m.form==Form::Ray ||
                    m.form==Form::Extended || m.form==Form::HorizontalRay;
    if (line && !m.locked) {
        menu->addSection("Attach first anchor");
        for (int k=1; k<=int(Link::Val); ++k) {
            const auto link=Link(k);
            auto* item=menu->addAction(linkTitle(link),this,[this,link]{
                if (auto* mark=sheet_.draft()) market::attach(*mark,link);
            });
            item->setCheckable(true);
            item->setChecked(m.link==link);
            const int t=market::index(m.a.x());
            item->setEnabled(t>=market::oldest && t<market::latest);
        }
        menu->addAction(linkTitle(Link::Fixed),this,[this]{
            if (auto* mark=sheet_.draft()) market::attach(*mark,Link::Fixed);
        })->setEnabled(m.link!=Link::Fixed);
        menu->addSeparator();
    }
    menu->addAction(m.locked ? "Unlock" : "Lock",this,[this]{ sheet_.toggle(Adjustment::Lock); });
    menu->addAction("Duplicate",this,[this,i]{ action(i,true); });
    menu->addAction("Hide",this,[this,i]{ action(i,false); });
    menu->addAction("Delete",this,[this]{ remove(); })->setEnabled(!m.locked);
    connect(menu,&QMenu::aboutToHide,this,[this]{ QTimer::singleShot(0,this,[this]{
        if (sheet_.editing()>=0 && picker_->isHidden() && !drag_) acceptPreview();
    }); });
    menu->popup(mapToGlobal(at));
}

void Board::mousePressEvent(QMouseEvent* e) {
    const auto at=e->position().toPoint();
    if (e->button()==Qt::RightButton) { context(at); return; }
    if (e->button()!=Qt::LeftButton) return;
    press_=at; initial_=window_;
    if (!plot().contains(at)) {
        axis_=at.x()>=plot().width() ? 2 : 1;
        if (axis_==2) autoFit=false;
        return;
    }
    if (placing_) {
        adjust(at);
        placing_=false;
        beginPreview(at);
        return;
    }
    if (sheet_.preview() && !sheet_.preview()->locked) {
        handle_=handleAt(at);
        if (handle_>=0 || (sheet_.editing()>=0 && hitAt(at)==sheet_.editing())) {
            drag_=*sheet_.preview();
            moved_=false;
            timer_.stop();
            picker_->hide();
            return;
        }
    }
    acceptPreview();
    if (tool_) {
        const auto hold=holdMs;
        holdMs=0;
        Canvas::mousePressEvent(e);
        holdMs=hold;
    } else Canvas::mousePressEvent(e);
}

void Board::adjust(QPoint at) {
    auto* m=sheet_.draft();
    if (!m) return;
    const auto view=mapping();
    const auto point=market::snap(view,market::world(view,at),magnet);
    if (placing_) m->c=point;
    else if (drag_) {
        *m=*drag_;
        if (handle_<0) market::shift(*m,market::world(view,at)-market::world(view,press_));
        else if (handle_==0) m->a=point;
        else if (handle_==1) m->z=point;
        else if (handle_==2) m->c=point;
        else if (handle_==3) { m->a.setY(point.y()); m->z.setX(point.x()); }
        else { m->a.setX(point.x()); m->z.setY(point.y()); }
        if (m->link!=Link::Fixed && !market::attach(*m,m->link,handle_<0)) *m=*drag_;
        if (m->form==Form::Long || m->form==Form::Short) {
            const int sign=m->form==Form::Long ? 1 : -1;
            m->z.setY(m->a.y()+sign*std::max(1.,sign*(m->z.y()-m->a.y())));
            m->c.setY(m->a.y()-sign*std::max(1.,sign*(m->a.y()-m->c.y())));
            m->c.setX(m->z.x());
        }
    }
    update();
}

void Board::mouseMoveEvent(QMouseEvent* e) {
    const auto at=e->position().toPoint();
    cursorPos_=at;
    if (axis_) {
        window_=initial_;
        const double f=std::exp(std::clamp(axis_==2 ? at.y()-press_.y() : press_.x()-at.x(),-600,600)*.005);
        zoom(press_,axis_==1 ? f : 1,axis_==2 ? f : 1);
    } else if (placing_ || drag_) {
        if (placing_ || moved_ || (at-press_).manhattanLength()>2) { moved_=true; adjust(at); }
    } else {
        Canvas::mouseMoveEvent(e);
        if (!busy()) setCursor(at.x()>=plot().width() ? Qt::SizeVerCursor :
            at.y()>=plot().height() ? Qt::SizeHorCursor : handleAt(at)>=0 ? Qt::OpenHandCursor : Qt::CrossCursor);
    }
}

void Board::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button()!=Qt::LeftButton) return;
    if (axis_) { axis_=0; return; }
    const auto at=e->position().toPoint();
    if (drag_) {
        if (moved_ || (at-press_).manhattanLength()>2) adjust(at);
        drag_.reset();
        beginPreview(at);
        return;
    }
    const bool tap=plot().contains(at) && !tool_ && (at-press_).manhattanLength()<=slop &&
        (intentState()==Intent::Pending || (holdMs==0 && intentState()==Intent::Draw));
    Canvas::mouseReleaseEvent(e);
    if (tap && !sheet_.preview()) {
        const int i=hitAt(at);
        if (i>=0) { sheet_.edit(i); beginPreview(at); }
    }
}

void Board::stopInteraction() {
    axis_=0;
    if (drag_) {
        if (auto* m=sheet_.draft()) *m=*drag_;
        drag_.reset();
        beginPreview(press_);
    }
}
} // namespace sketch
