#include "Board.hpp"
#include <QMouseEvent>
#include <QInputDialog>
#include <QNativeGestureEvent>
#include <cmath>
#include <QKeyEvent>
#include <QResizeEvent>

namespace sketch {
Board::Board(QWidget* parent) : Canvas(parent), picker_(new Picker(this)) {
    setObjectName("board");
    picker_->choose = [this](Form form){
        if (!sheet_.preview() || sheet_.preview()->form==form) return;
        sheet_.choose(form);
        changedForm();
    };
    picker_->tint = [this](int i){ sheet_.tint(i); sync(); };
    picker_->toggle = [this](Adjustment a){ sheet_.toggle(a); sync(); };
    picker_->accept = [this]{ acceptPreview(); };
    picker_->discard = [this]{ escape(); };
    picker_->remove = [this]{ remove(); };
    picker_->hovering = [this](bool active){ pause(active); };
    timer_.setInterval(16);
    timer_.setTimerType(Qt::PreciseTimer);
    connect(&timer_,&QTimer::timeout,this,&Board::tickPreview);
}

void Board::sync() {
    if (!file_.isEmpty() && saved_!=sheet_.revision()) saveTimer_.start(220);
    if (sheet_.preview() && !placing_) {
        picker_->refresh(*sheet_.preview());
    } else {
        timer_.stop();
        picker_->hide();
        hover_ = false;
    }
    update();
    if (changed) changed();
}

void Board::positionPicker() {
    if (placing_ || drag_) return;
    if (const auto* mark = sheet_.preview()) {
        picker_->place(*mark,plot(),anchor_,placement,sheet_.editing()>=0);
        clearPickerOverlap(*mark);
        pause(picker_->underMouse());
    }
}

void Board::beginPreview(QPoint at) {
    setFocus(Qt::OtherFocusReason);
    anchor_ = at;
    hover_ = false;
    setDuration(durationMs);
    positionPicker();
    sync();
}

void Board::setDuration(int ms) {
    durationMs = ms;
    timer_.stop();
    if (!timed()) {
        picker_->progress(-1);
        return;
    }
    countdown_.begin(durationMs);
    picker_->progress(1);
    elapsed_.start();
    pause(hover_);
}

void Board::durationMenu(bool open) {
    menu_ = open;
    pause(hover_);
}

void Board::received(Recording record, Analysis result) {
    const auto last = record.stroke.back().pos;
    sheet_.start(std::move(record),std::move(result),mapping(),tool_);
    applyMagnet();
    auto& m=*sheet_.draft();
    tool_.reset();
    hidden=false;
    if (m.form==Form::TrendFib || m.form==Form::Channel || m.form==Form::Pattern) {
        placing_=true;
        timer_.stop();
        picker_->hide();
        setMouseTracking(true);
        sync();
        return;
    }
    if (m.form==Form::Note) {
        m.text=QInputDialog::getText(this,"Sketch Lab","Note").trimmed().left(120);
        if (m.text.isEmpty()) { escape(); return; }
    }
    beginPreview({qRound(last.x),qRound(last.y)});
}

void Board::tickPreview() {
    if (!timed() || !timer_.isActive()) return;
    const auto ms = elapsed_.elapsed();
    if (countdown_.advance(int(ms-lastTick_))) acceptPreview();
    else picker_->progress(countdown_.fraction());
    lastTick_ = ms;
}

void Board::pause(bool hover) {
    hover_ = hover;
    if (!timed()) return;
    if (paused()) {
        tickPreview();
        timer_.stop();
        countdown_.pause(true);
    } else if (!timer_.isActive()) {
        lastTick_ = elapsed_.elapsed();
        countdown_.pause(false);
        timer_.start();
    }
    if (changed) changed();
}

bool Board::event(QEvent* e) {
    if (e->type()==QEvent::NativeGesture && !busy() && !drag_ && !axis_) {
        auto* g=static_cast<QNativeGestureEvent*>(e);
        if (g->gestureType()==Qt::ZoomNativeGesture) {
            const double factor=std::exp(-g->value());
            zoom(g->position(),g->modifiers()&Qt::ShiftModifier ? 1 : factor,factor);
            return true;
        }
    }
    if (e->type()==QEvent::KeyPress && sheet_.preview() && !placing_ && !drag_) {
        const auto* key = static_cast<QKeyEvent*>(e);
        switch (key->key()) {
        case Qt::Key_Tab: cycle(key->modifiers() & Qt::ShiftModifier ? -1 : 1); return true;
        case Qt::Key_Backtab: cycle(-1); return true;
        case Qt::Key_Return:
        case Qt::Key_Enter: acceptPreview(); return true;
        case Qt::Key_Delete:
        case Qt::Key_Backspace: remove(); return true;
        default: break;
        }
    }
    if (e->type()==QEvent::WindowDeactivate || e->type()==QEvent::WindowActivate) {
        inactive_ = e->type()==QEvent::WindowDeactivate;
        pause(hover_);
    }
    if (e->type()==QEvent::UngrabMouse || e->type()==QEvent::WindowDeactivate || e->type()==QEvent::Hide)
        stopInteraction();
    // The Lab explicitly accepts on close and page switch. A minimize only pauses.
    if (e->type()==QEvent::Hide || e->type()==QEvent::Show) {
        suspended_=e->type()==QEvent::Hide;
        pause(hover_);
    }
    return Canvas::event(e);
}

void Board::resizeEvent(QResizeEvent* e) {
    stopInteraction();
    invalidate();
    Canvas::resizeEvent(e);
    if (!sheet_.preview()) return;
    if (e->oldSize().width()>78 && e->oldSize().height()>34) {
        anchor_ = QPoint(qRound(double(anchor_.x())*plot().width()/(e->oldSize().width()-78)),
                         qRound(double(anchor_.y())*plot().height()/(e->oldSize().height()-34)));
    }
    positionPicker();
}

void Board::acceptPreview() {
    if (!sheet_.preview()) return;
    if (placing_ || drag_) { escape(); return; }
    sheet_.accept();
    sync();
}

void Board::escape() {
    tool_.reset();
    drag_.reset();
    placing_=false;
    axis_=0;
    cancel();
    sheet_.discard();
    sync();
}

void Board::applyMagnet() {
    auto* m=sheet_.draft();
    if (!m || m->locked || sheet_.editing()>=0 || magnet==Magnet::Off ||
        m->form==Form::Ink || m->form==Form::Long || m->form==Form::Short) return;
    const auto view=mapping();
    const auto a=market::snap(view,m->a,magnet), z=market::snap(view,m->z,magnet);
    // Do not collapse a complete stroke into an invisible point.
    if (a==z && m->a!=m->z) return;
    m->a=a;
    m->z=z;
}

void Board::changedForm() {
    applyMagnet();
    const auto* m=sheet_.preview();
    if (m && !m->locked && (m->form==Form::TrendFib || m->form==Form::Channel || m->form==Form::Pattern))
        placing_=true;
    if (m && !placing_) clearPickerOverlap(*m);
    if (timed()) setDuration(durationMs);
    sync();
}

void Board::cycle(int step) {
    if (!sheet_.preview()) return;
    sheet_.cycle(step);
    changedForm();
}

void Board::undo() { stopInteraction(); placing_=false; cancel(); sheet_.undo(); sync(); }
void Board::redo() { stopInteraction(); placing_=false; cancel(); sheet_.redo(); sync(); }
void Board::remove() { stopInteraction(); placing_=false; sheet_.remove(); sync(); }
void Board::clearBoard() { stopInteraction(); placing_=false; cancel(); sheet_.clear(); sync(); }
} // namespace sketch
