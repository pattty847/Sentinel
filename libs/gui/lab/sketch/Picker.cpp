#include "Board.hpp"
#include "Market.hpp"
#include <QEnterEvent>
#include <QPainter>
#include <QPainterPath>
#include <algorithm>

namespace sketch {
namespace {
constexpr int widthInline = 244, headerHeight = 46, rowHeight = 34;
const QColor surface("#171e25"), muted("#9aadb9"), paper("#e9eff1");

QColor tintOf(QColor color, int opacity) {
    color.setAlpha(opacity);
    return color;
}

void linePen(QPainter& p, QColor color, double width = 1.6) {
    p.setPen(QPen(color,width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
}

void glyph(QPainter& p, Form form, QPointF center, QColor color) {
    p.save();
    p.translate(center);
    linePen(p,color);
    if (form==Form::HorizontalRay) {
        p.drawEllipse(QPointF(-7,0),2.,2.);
        p.drawLine(-5,0,9,0);
        p.drawPolyline(QPolygonF{{5,-3},{9,0},{5,3}});
    } else if (form==Form::Vertical) {
        p.drawLine(0,-9,0,9);
        p.drawEllipse(QPointF(0,0),2.,2.);
    } else if (form==Form::Channel) {
        p.drawLine(-8,1,8,-8); p.drawLine(-8,8,8,-1);
    } else if (form==Form::Range) {
        p.drawRoundedRect(QRectF(-8,-6,16,12),1,1);
        p.drawLine(-5,3,5,-3); p.drawLine(1,-3,5,-3); p.drawLine(5,-3,5,0);
    } else if (form==Form::Profile) {
        for (int i=0;i<5;++i) p.drawLine(-7,i*3-6,8-std::abs(i-2)*5,i*3-6);
    } else if (form==Form::Vwap) {
        p.drawPolyline(QPolygonF{{-8,6},{-4,1},{0,3},{7,-6}});
        p.drawLine(-8,6,-8,-6);
    } else if (form==Form::Long || form==Form::Short) {
        if (form==Form::Short) p.scale(1,-1);
        p.drawLine(-8,1,8,1); p.drawLine(0,7,0,-7);
        p.drawPolyline(QPolygonF{{-4,-3},{0,-7},{4,-3}});
    } else if (form==Form::Pattern) {
        for (int i=0;i<3;++i) {
            p.drawLine(-6+i*6,1-4*i,-6+i*6,9-4*i);
            p.drawRect(QRectF(-7.5+i*6,3-4*i,3,4));
        }
    } else if (form==Form::Note) {
        p.drawLine(-7,-6,7,-6); p.drawLine(0,-6,0,7); p.drawLine(-3,7,3,7);
    } else if (form==Form::TrendFib) {
        p.drawPolyline(QPolygonF{{-8,7},{-2,-6},{3,3},{8,-8}});
        p.drawLine(1,-4,9,-4);
    } else if (form==Form::Ellipse) {
        p.drawEllipse(QRectF(-8,-6,16,12));
    } else if (form==Form::Box) {
        p.drawRoundedRect(QRectF(-8,-6,16,12),1,1);
    } else if (form==Form::Retracement || form==Form::Extension) {
        if (form==Form::Extension) p.scale(1,-1);
        for (int i=0; i<4; ++i) p.drawLine(-8+i*3,-6+i*4,8,-6+i*4);
        p.drawLine(-8,-6,1,6);
    } else if (form==Form::Ink) {
        QPainterPath path;
        path.moveTo(-9,4);
        path.cubicTo(-3,-9,2,-8,-1,0);
        path.cubicTo(-4,9,3,5,9,-4);
        p.drawPath(path);
    } else if (form==Form::Horizontal) {
        p.drawLine(-9,0,9,0);
        p.drawEllipse(QPointF(0,0),2.,2.);
    } else {
        p.rotate(-34);
        p.drawLine(-9,0,9,0);
        for (int side : {-1,1}) {
            if (form==Form::Extended || (form==Form::Ray && side==1)) {
                p.drawPolyline(QPolygonF{{5.*side,-3},{9.*side,0},{5.*side,3}});
            } else {
                p.setBrush(surface);
                p.drawEllipse(QPointF(8*side,0),2.,2.);
            }
        }
    }
    p.restore();
}

// Keep ordinary buttons for keyboard semantics, pointer capture and accessibility.
// The geometry icons use the same coordinate system at every display scale.
class Key final : public QPushButton {
public:
    enum Kind { Option, Swatch, Accept, Cancel, Delete, Weight, Snap, Dash, Lock };
    Key(QWidget* owner, Kind kind, const QString& label, const char* id)
        : QPushButton(label,owner), kind_(kind) {
        setObjectName(id);
        setAccessibleName(label);
        setToolTip(label);
        setCheckable(kind>=Weight);
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
    }
    Form form = Form::Line;
    QColor ink = muted;
    bool selected = false, mini = false;
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto r = QRectF(rect()).adjusted(1,1,-1,-1);
        const auto center = r.center();
        if (!isEnabled()) p.setOpacity(.43);
        const QColor color = kind_==Delete ? QColor("#ff988a") : ink;
        if (mini || kind_>=Weight) {
            paintIcon(p,r,color);
            return;
        }
        if (kind_==Swatch) {
            p.setPen(Qt::NoPen);
            p.setBrush(color);
            const auto tile = r.adjusted(2,2,-2,-2);
            p.drawRoundedRect(tile,5,5);
            if (selected) {
                linePen(p,surface,2);
                p.translate(center);
                p.drawPolyline(QPolygonF{{-5,0},{-1,4},{6,-4}});
            } else if (underMouse()) {
                linePen(p,paper,1);
                p.drawRoundedRect(r,7,7);
            }
            return;
        }
        p.setPen(Qt::NoPen);
        if (selected || underMouse() || kind_==Accept) {
            p.setBrush(tintOf(color,isDown() ? 65 : selected ? 34 : 24));
            p.drawRoundedRect(r,7,7);
        }
        if (kind_==Option) {
            glyph(p,form,{18.,center.y()},selected ? color : muted);
            p.setPen(selected ? color : paper);
            p.drawText(r.adjusted(34,0,-3,0),Qt::AlignVCenter|Qt::AlignLeft,this->text());
            return;
        }
        p.translate(center);
        drawSymbol(p,color);
    }
private:
    void paintIcon(QPainter& p,const QRectF& r,QColor color) const {
        p.translate(r.center());
        const bool active = selected || isChecked();
        if (kind_==Swatch) {
            p.setBrush(color);
            p.setPen(Qt::NoPen);
            p.drawEllipse(QPointF(),7.,7.);
            if (active || underMouse()) {
                linePen(p,active ? paper : muted,1.25);
                p.drawEllipse(QPointF(),10.,10.);
            }
            return;
        }
        if (active || underMouse()) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(isDown() ? "#424d5d" : active ? "#262c37" : "#1c222c"));
            p.drawRoundedRect(QRectF(-14,-14,28,28),6,6);
        }
        drawSymbol(p,active || (underMouse() && kind_!=Delete) ? paper : color);
    }
    void drawSymbol(QPainter& p,QColor color) const {
        linePen(p,color,mini ? 1.5 : 1.8);
        switch (kind_) {
        case Option: glyph(p,form,{},color); break;
        case Accept:
            if (mini) linePen(p,QColor("#27d3a2"),1.7);
            p.drawPolyline(QPolygonF{{-5,0},{-1.5,3.5},{5.5,-4}});
            break;
        case Cancel:
            p.drawLine(-4,-4,4,4);
            p.drawLine(-4,4,4,-4);
            break;
        case Delete:
            p.drawLine(-6,-4,6,-4);
            p.drawLine(-2,-7,2,-7);
            p.drawPolyline(QPolygonF{{-5,-1},{-4,6},{4,6},{5,-1}});
            break;
        case Weight:
            for (int i=0; i<3; ++i) {
                linePen(p,color,1.+i);
                p.drawLine(-6,4*i-5,6,4*i-5);
            }
            break;
        case Snap:
            p.drawArc(QRectF(-6,-7,12,12),0,180*16);
            p.drawArc(QRectF(-2.5,-3.5,5,5),0,180*16);
            for (int s : {-1,1}) {
                p.drawPolyline(QPolygonF{{6.*s,-1},{6.*s,6},{2.5*s,6},{2.5*s,-1}});
                p.drawLine(QPointF(6*s,2),QPointF(2.5*s,2));
            }
            break;
        case Dash:
            p.drawLine(-7,-3,7,-3);
            for (int x : {-7,-1,5}) p.drawLine(x,3,x+2,3);
            break;
        case Lock:
            p.drawRoundedRect(QRectF(-5.5,-1,11,8),1.5,1.5);
            p.drawArc(QRectF(-3.5,-7,7,7),180*16,(isChecked() ? -180 : -154)*16);
            p.drawLine(QPointF(-3.5,-3.5),QPointF(-3.5,-1));
            if (isChecked()) p.drawLine(QPointF(3.5,-3.5),QPointF(3.5,-1));
            break;
        case Swatch: break;
        }
    }
    Kind kind_;
};
} // namespace

Picker::Picker(QWidget* parent) : QFrame(parent) {
    setObjectName("picker");
    setCursor(Qt::ArrowCursor);
    setStyleSheet("QFrame#picker, QWidget#head, QWidget#palette, QPushButton { background:transparent; border:none; padding:0; min-height:0; }");
    head_ = new QWidget(this);
    head_->setObjectName("head");
    ok_ = new Key(head_,Key::Accept,"Accept drawing","apply");
    cancel_ = new Key(head_,Key::Cancel,"Cancel change","cancel");
    remove_ = new Key(head_,Key::Delete,"Delete drawing","remove");
    connect(ok_,&QPushButton::clicked,this,[this]{ accept(); });
    connect(cancel_,&QPushButton::clicked,this,[this]{ discard(); });
    connect(remove_,&QPushButton::clicked,this,[this]{ remove(); });
    palette_ = new QWidget(this);
    palette_->setObjectName("palette");
    const QStringList names{"Gold","Blue","Mint","Coral","Lilac","White"};
    for (int i=0; i<names.size(); ++i) {
        auto* b = new Key(palette_,Key::Swatch,names[i],"swatch");
        b->ink = boardColor(i);
        colors_.append(b);
        connect(b,&QPushButton::clicked,this,[this,i]{ tint(i); });
    }
    auto control = [this](Key::Kind kind, const QString& name, const char* id, Adjustment a) {
        auto* button = new Key(this,kind,name,id);
        connect(button,&QPushButton::clicked,this,[this,a]{ toggle(a); });
        return button;
    };
    weight_ = control(Key::Weight,"Thick stroke","weight",Adjustment::Weight);
    snap_ = control(Key::Snap,"Snap to source interval / $10","snap",Adjustment::Snap);
    dash_ = control(Key::Dash,"Dashed stroke","dash",Adjustment::Dash);
    lock_ = control(Key::Lock,"Lock drawing","lock",Adjustment::Lock);
    hide();
}

void Picker::place(const Mark& mark, QRect plot, QPoint at, Placement placement, bool editing) {
    const bool docked = placement==Placement::Docked;
    compactMode_ = placement==Placement::Compact;
    for (auto* b : {weight_,snap_,dash_}) b->setVisible(compactMode_);
    for (auto* b : {ok_,cancel_,remove_}) static_cast<Key*>(b)->mini = compactMode_;
    editing_ = editing;
    for (auto* b : options_) delete b;
    options_.clear();
    for (const auto form : mark.source->options) {
        auto* b = new Key(palette_,Key::Option,title(form),"option");
        b->form = form;
        b->mini = compactMode_;
        b->show();
        options_.append(b);
        connect(b,&QPushButton::clicked,this,[this,form]{ choose(form); });
    }
    const int rows = int(options_.size());
    paletteHeight_ = std::max(174,rows*rowHeight+12);
    constexpr int gap = 12;
    int x = at.x()+gap;
    if (x+widthInline+6>plot.width()) x = at.x()-gap-widthInline;
    const bool down = mark.a.y() >= mark.z.y();
    int y = down ? at.y()+gap : at.y()-gap-headerHeight;
    if (y+headerHeight>plot.height()-6) y = at.y()-gap-headerHeight;
    if (y<6) y = at.y()+gap;
    above_ = y+headerHeight+paletteHeight_>plot.height()-6 && y>(plot.height()-headerHeight)/2;
    inlineHeader_ = {std::clamp(x,6,plot.width()-widthInline-6),y,widthInline,headerHeight};
    strip_ = docked && arrangeStrip(plot.width(),editing || mark.locked);
    if (compactMode_) {
        // Reserve room for the three profile level labels beside its right edge.
        if (mark.form==Form::Profile && at.x()+400<=plot.width()) at.rx()+=82;
        arrangeCompact(plot,at,down);
    } else if (!strip_) {
        for (int i=0; i<colors_.size(); ++i)
            colors_[i]->setGeometry(203,(paletteHeight_-162)/2+27*i,30,27);
        for (int i=0; i<rows; ++i)
            options_[i]->setGeometry(7,(paletteHeight_-rows*rowHeight)/2+rowHeight*i,183,rowHeight);
        expand(editing || docked);
    }
    head_->raise();
    const int offset = head_->width()-73;
    ok_->setGeometry(offset,7,32,32);
    cancel_->setGeometry(offset+33,7,32,32);
    remove_->setGeometry(offset-34,7,32,32);
    refresh(mark);
    show();
    raise();
}

void Picker::arrangeCompact(QRect plot,QPoint at,bool down) {
    constexpr int w = 300, h = 136, gap = 12;
    const int right = plot.width()-w-6, bottom = plot.height()-h-6;
    int x = at.x()+gap;
    if (x>right) x = at.x()-gap-w;
    int y = down ? at.y()+gap : at.y()-gap-h;
    if (y>bottom) y = at.y()-gap-h;
    if (y<6) y = at.y()+gap;
    setGeometry(std::clamp(x,6,right),std::clamp(y,6,bottom),w,h);
    palette_->setGeometry(rect());
    palette_->show();
    const int actions = editing_ ? 107 : 73;
    head_->setGeometry(w-actions,0,actions,46);
    const int n = int(options_.size());
    const int available = w-actions-12;
    const int cell = std::min(43,available/n);
    const int start = 6+(available-cell*n)/2;
    for (int i=0; i<n; ++i) options_[i]->setGeometry(start+i*cell,5,cell,36);
    for (int i=0; i<colors_.size(); ++i) colors_[i]->setGeometry(9+i*25,93,25,36);
    int left = 168;
    for (auto* b : {weight_,snap_,dash_,lock_}) {
        b->setGeometry(left,93,31,36);
        left += 31;
    }
}

void Picker::paintCompact(QPainter& p) {
    const QRectF body = QRectF(rect()).adjusted(.5,.5,-.5,-.5);
    const QColor divider("#252d38");
    p.setPen(QColor("#36404c"));
    p.setBrush(QColor("#0c1016"));
    p.drawRoundedRect(body,9,9);
    p.setPen(divider);
    for (int y : {45,89}) p.drawLine(1,y,width()-2,y);
    p.drawLine(head_->x()-2,14,head_->x()-2,32);
    p.drawLine(164,103,164,119);

    QFont font("Menlo");
    font.setPixelSize(11);
    p.setFont(font);
    const auto fm = p.fontMetrics();
    int used = 0;
    for (const auto& s : metrics_) used += fm.horizontalAdvance(s);
    const int pairs=int(metrics_.size())/2;
    const int space = (width()-24-used-4*pairs)/std::max(1,pairs-1);
    int x = 12;
    for (int i=0; i<metrics_.size(); ++i) {
        p.setPen(i%2 ? paper : muted);
        p.drawText(x,65,metrics_[i]);
        x += fm.horizontalAdvance(metrics_[i])+(i%2 ? space : 4);
    }
    const QRectF track(12,74,width()-24,3.5);
    QPainterPath split;
    split.addRoundedRect(track,1.75,1.75);
    p.save();
    p.setClipPath(split);
    p.fillRect(track,divider);
    if (upShare_>=0) {
        const double green = track.width()*upShare_;
        p.fillRect(track.adjusted(0,0,green-track.width(),0),QColor("#19c49a"));
        if (upShare_<1) p.fillRect(track.adjusted(green+(green>0 ? 1 : 0),0,0,0),QColor("#f15e62"));
    }
    p.restore();
    if (fraction_>=0 && !editing_) {
        QPainterPath clip;
        clip.addRoundedRect(body,9,9);
        p.setClipPath(clip);
        p.fillRect(QRectF(0,height()-4,width(),4),divider);
        p.fillRect(QRectF(0,height()-4,width()*fraction_,4),QColor("#e5a439"));
    }
}

bool Picker::arrangeStrip(int width,bool editing) {
    int needed = 100;
    for (auto* option : options_) needed += option->fontMetrics().horizontalAdvance(option->text())+46;
    const int actions = editing ? 107 : 73;
    const int total = 46+needed+actions;
    if (total>width-12) return false;
    setGeometry((width-total)/2,12,total,52);
    palette_->setGeometry(46,0,needed,52);
    palette_->show();
    head_->setGeometry(total-actions,3,actions,46);
    int x = 0;
    for (auto* option : options_) {
        const int w = option->fontMetrics().horizontalAdvance(option->text())+46;
        option->setGeometry(x,8,w,36);
        x += w;
    }
    for (int i=0; i<colors_.size(); ++i) colors_[i]->setGeometry(x+10+28*(i%3),2+24*(i/3),28,24);
    return true;
}

void Picker::expand(bool open) {
    if (compactMode_ || strip_) return;
    const int more = open ? paletteHeight_ : 0;
    QRect full = inlineHeader_.adjusted(0,above_ ? -more : 0,0,above_ ? 0 : more);
    full.moveTop(std::clamp(full.top(),4,std::max(4,parentWidget()->height()-34-full.height()-4)));
    setGeometry(full);
    head_->setGeometry(0,above_ ? more : 0,widthInline,headerHeight);
    palette_->setGeometry(0,above_ ? 0 : headerHeight,widthInline,paletteHeight_);
    if (!lock_->isHidden()) lock_->move(remove_->pos()+head_->pos());
    palette_->setVisible(open);
    update();
}

void Picker::refresh(const Mark& mark) {
    accent_ = boardColor(mark.color);
    form_ = mark.form;
    auto* acceptKey = static_cast<Key*>(ok_);
    weight_->setChecked(mark.heavy);
    snap_->setChecked(mark.snapped && form_!=Form::Ink);
    dash_->setChecked(mark.dashed);
    lock_->setChecked(mark.locked);
    lock_->setToolTip(mark.locked ? "Unlock drawing" : "Lock drawing");
    weight_->setEnabled(!mark.locked);
    snap_->setEnabled(!mark.locked && form_!=Form::Ink && mark.link==Link::Fixed &&
        form_!=Form::Long && form_!=Form::Short && form_!=Form::Pattern && form_!=Form::Vwap &&
        form_!=Form::Profile && form_!=Form::TrendFib && form_!=Form::Channel);
    dash_->setEnabled(!mark.locked);
    remove_->setEnabled(!mark.locked);
    remove_->setVisible(editing_ && (compactMode_ || !mark.locked));
    lock_->setVisible(compactMode_ || mark.locked);
    if (!compactMode_ && mark.locked) {
        lock_->setGeometry(remove_->geometry().translated(head_->pos()));
        lock_->raise();
    }
    if (compactMode_) {
        const auto stats = market::measure(mark);
        const int n = stats.up+stats.down;
        upShare_ = n ? double(stats.up)/n : -1;
        const QString duration = stats.minutes<60 ? QString("%1m").arg(stats.minutes)
            : QString("%1h%2m").arg(stats.minutes/60).arg(stats.minutes%60,2,10,QChar('0'));
        const auto move = (stats.percent>0 && !stats.range ? "+" : "") +
                          QString::number(stats.percent,'f',2) + "%";
        metrics_ = {stats.range ? "RANGE" : "MOVE",move,"SPAN",duration,
                    "UP",n ? QString::number(stats.up) : "–","DOWN",n ? QString::number(stats.down) : "–"};
        if (form_==Form::Long || form_==Form::Short) {
            const auto risk=std::max(1.,std::abs(mark.c.y()-mark.a.y()));
            metrics_={"RISK",QString::number(risk,'f',0),"R:R",QString::number(std::abs(mark.z.y()-mark.a.y())/risk,'f',2),
                      "SPAN",duration};
        } else if (form_==Form::Profile || form_==Form::Vwap) {
            const int start=market::index(form_==Form::Vwap ? mark.a.x() : std::min(mark.a.x(),mark.z.x()));
            const int end=form_==Form::Vwap ? market::latest :
                int(std::ceil((std::max(mark.a.x(),mark.z.x())-market::origin)/market::minute));
            market::Rows rows;
            const auto b=market::bar(start,end-start,&rows);
            if (b.count) {
                const auto l=market::levels(rows);
                if (form_==Form::Profile) metrics_={"POC",QString::number(l.poc),"VAH",QString::number(l.vah),"VAL",QString::number(l.val)};
                else metrics_={"VWAP",QString::number(b.value/b.volume,'f',1),"BTC",QString::number(b.volume,'f',0),"MIN",QString::number(b.count)};
                double buy=0;
                for (const auto& r : rows) buy+=r.second.buy;
                upShare_=std::clamp(buy/b.volume,0.,1.);
            }
        }
        setAccessibleDescription(metrics_.join(" "));
    } else setAccessibleDescription({});
    acceptKey->ink = accent_;
    acceptKey->update();
    for (int i=0; i<colors_.size(); ++i) {
        auto* key = static_cast<Key*>(colors_[i]);
        key->mini = compactMode_;
        key->setEnabled(!mark.locked);
        key->selected = i==mark.color;
        key->update();
    }
    for (auto* option : options_) {
        auto* key = static_cast<Key*>(option);
        key->selected = key->form==form_;
        key->setEnabled(!mark.locked);
        key->ink = compactMode_ ? muted : accent_;
        key->update();
    }
    update();
}

void Picker::progress(double fraction) {
    fraction_ = fraction;
    update();
}

void Picker::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    if (compactMode_) {
        paintCompact(p);
        return;
    }
    const QRectF body = QRectF(rect()).adjusted(.5,.5,-.5,-.5);
    p.setPen(QPen(QColor("#3c4953"),1));
    p.setBrush(surface);
    p.drawRoundedRect(body,13,13);
    const QPointF center(24,head_->y()+23);
    if (fraction_>=0 && !editing_) {
        linePen(p,QColor("#37434c"),2);
        const QRectF ring(center.x()-15,center.y()-15,30,30);
        p.drawEllipse(ring);
        linePen(p,accent_,2);
        p.drawArc(ring,90*16,-qRound(5760*fraction_));
    }
    glyph(p,form_,center,accent_);
    if (strip_) return;
    p.setPen(paper);
    auto font = p.font();
    font.setWeight(QFont::DemiBold);
    p.setFont(font);
    const int available = editing_ ? 93 : 101;
    const auto name = title(form_);
    if (p.fontMetrics().horizontalAdvance(name)>available) {
        font.setPixelSize(12);
        p.setFont(font);
    }
    p.drawText(QRectF(44,head_->y(),available,headerHeight),Qt::AlignLeft|Qt::AlignVCenter,name);
    if (!palette_->isHidden()) {
        p.setPen(QColor("#354049"));
        const int y = above_ ? head_->y() : headerHeight;
        p.drawLine(12,y,width()-12,y);
        p.drawLine(196,palette_->y()+9,196,palette_->y()+paletteHeight_-9);
    } else {
        linePen(p,muted,1.4);
        p.translate(154,center.y());
        if (above_) p.scale(1,-1);
        p.drawPolyline(QPolygonF{{-4,-2},{0,2},{4,-2}});
    }
}

void Picker::enterEvent(QEnterEvent* e) {
    hovering(true);
    expand(true);
    QFrame::enterEvent(e);
}
void Picker::leaveEvent(QEvent* e) {
    hovering(false);
    if (isVisible() && !strip_ && !editing_) expand(false);
    QFrame::leaveEvent(e);
}
} // namespace sketch
