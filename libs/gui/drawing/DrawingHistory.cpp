#include "drawing/ChartDrawing.hpp"
#include <QLineF>
#include <algorithm>
#include <cmath>

namespace chart {
void DrawingMailbox::Book::apply(const Change& change,bool forward) {
    if (!change.beforeClear.empty()) {
        if (forward) std::erase_if(marks,[](const Drawing& d){ return !d.locked; });
        else marks=change.beforeClear;
        return;
    }
    const auto& value=forward ? change.after : change.before;
    auto it=marks.begin()+change.index;
    if (!value) marks.erase(it);
    else if (change.before && change.after) *it=*value;
    else marks.insert(it,*value);
}

void DrawingMailbox::Book::push(Change change) {
    if (change.beforeClear.empty() && change.before==change.after) return;
    apply(change,true);
    history.resize(cursor);
    history.push_back(std::move(change));
    if (history.size()>64) history.pop_front();
    cursor=history.size();
}

void DrawingMailbox::select(const QString& symbol) {
    endDrag(true);
    accept();
    studies.clear();
    ranges.clear();
    ruler.reset();
    snap.reset();
    strokeStart.reset();
    book=symbol.isEmpty() ? nullptr : &symbols[symbol];
    active=book ? &book->marks : nullptr;
    camera=pressCamera={};
    preview.clear();
    ++revision;
}

size_t DrawingMailbox::indexOf(uint64_t id) const {
    auto it=std::find_if(active->begin(),active->end(),[&](const auto& mark){return mark.id==id;});
    return size_t(it-active->begin());
}

static double priceLevelStep(const TimeAxisMapping& camera,sentinel::PriceDisplayUnit unit) {
    const auto pixel=std::abs(camera.screenYToPrice(1)-camera.screenYToPrice(0));
    if (!std::isfinite(pixel) || pixel<=0) return unit.toRaw(.01);
    return std::min(unit.toRaw(.01),std::pow(10.,std::floor(std::log10(pixel))));
}

bool DrawingMailbox::placeLevel(double price) {
    if (!book || hidden || !std::isfinite(price) || dragging()) return false;
    accept();
    Drawing d;
    d.id=next_++;
    d.tool=DrawingTool::Level;
    d.a=d.z=QPointF(0,price); // No time extent. Both plot edges come from the current frame.
    d.color=color_;
    d.levelStep=priceLevelStep(camera,unit);
    auto source=std::make_shared<GestureSource>();
    source->options={d.tool};
    d.source=std::move(source);
    book->push({active->size(),{},std::move(d),{}});
    ++revision;
    return true;
}

bool DrawingMailbox::placeRange(QPointF start,QPointF end) {
    if (!book || hidden || dragging() || !std::isfinite(start.x()+start.y()+end.x()+end.y())) return false;
    accept();
    Drawing d;
    d.id=next_++;
    d.tool=DrawingTool::Range;
    d.a=start; // The start price is the percent base. Direction is kept, never normalized.
    d.z=end;
    d.color=color_;
    auto source=std::make_shared<GestureSource>();
    source->options={d.tool};
    d.source=std::move(source);
    d.rebuild();
    book->push({active->size(),{},std::move(d),{}});
    ++revision;
    return true;
}

size_t DrawingMailbox::unlockedCount() const {
    size_t count=draft && !draft->locked ? 1 : 0;
    if (active) for (const auto& d:*active)
        if (!d.locked && (!draft || d.id!=draft->id)) ++count;
    return count;
}

bool DrawingMailbox::clearUnlocked() {
    if (!book || hidden || dragging() || !unlockedCount()) return false;
    accept(); // Include a visible pending drawing and the inspector's latest lock state.
    book->push({0,{},{},book->marks});
    ++revision;
    return true;
}

// Close to its chord all the way and never turning back. Stricter than the recognizer, so a
// bend or a loop shows its ink. Stops at the first sample that leaves the line.
static bool straightStroke(const sketch::Stroke& stroke) {
    const auto from=stroke.front().pos, to=stroke.back().pos;
    const double dx=to.x-from.x, dy=to.y-from.y, chord=std::hypot(dx,dy);
    if (!(chord>=8)) return false;
    const double slack=std::max(3.,chord*.06);
    double reached=0;
    for (const auto& sample : stroke) {
        const double x=sample.pos.x-from.x, y=sample.pos.y-from.y;
        const double along=(x*dx+y*dy)/chord, off=std::abs(x*dy-y*dx)/chord;
        if (!(off<=slack && along>=reached-slack && along<=chord+slack)) return false;
        reached=std::max(reached,along);
    }
    return true;
}

std::optional<std::pair<QPointF,QPointF>> DrawingMailbox::snappedLine() const {
    if ((!strokeStart && !snap) || preview.size()<2 || !straightStroke(preview)) return {};
    const auto raw=[&](sketch::Point p) { return drawingWorld(pressCamera,{p.x,p.y}); };
    const std::pair line{strokeStart.value_or(raw(preview.front().pos)),snap.value_or(raw(preview.back().pos))};
    if (line.first==line.second) return {}; // recognizeDrawing keeps the raw ends then
    return line;
}

void DrawingMailbox::finishStroke() {
    accept();
    if (book && camera.valid && pressCamera.valid && preview.size()>1) {
        auto drawing=recognizeDrawing(preview,pressCamera,strokeStart,snap);
        if (!drawing.segments.empty()) {
            drawing.id=next_++;
            drawing.color=color_;
            draft=std::move(drawing);
        }
    }
    preview.clear();
    ++revision;
}

void DrawingMailbox::discard() {
    drag_.reset();
    draft.reset();
    editing=false;
    ++revision;
}

void DrawingMailbox::accept() {
    if (!draft) return;
    endDrag(true);
    const auto i=editing ? indexOf(draft->id) : active->size();
    if (!editing) book->push({i,{},*draft,{}});
    else if (i<active->size()) book->push({i,active->at(i),*draft,{}});
    color_=draft->color;
    discard();
}

bool DrawingMailbox::remove() {
    if (!draft || draft->locked || dragging()) return false;
    if (editing) {
        const auto i=indexOf(draft->id);
        if (i<active->size()) book->push({i,active->at(i),{},{}});
    }
    discard();
    return true;
}

bool DrawingMailbox::undo() {
    if (draft) { discard(); return true; }
    if (!book || !book->cursor) return false;
    book->apply(book->history[--book->cursor],false);
    ++revision;
    return true;
}

bool DrawingMailbox::redo() {
    if (draft || !book || book->cursor==book->history.size()) return false;
    book->apply(book->history[book->cursor++],true);
    ++revision;
    return true;
}

const StudyResult* DrawingMailbox::study(const Drawing& d) const {
    if (!isStudy(d.tool) || !camera.valid) return nullptr;
    auto it=studies.find(d.id);
    if (it==studies.end()) return nullptr;
    const auto& s=it->second;
    if (s.timeframe!=std::max(1000.,camera.appendMs) || now<s.through) return nullptr;
    if (d.tool==DrawingTool::Vwap && s.through) {
        const auto window=vwapWindow(camera.viewEndMs,now,s.timeframe);
        const bool livePoint=s.provisional && !s.curve.empty() && s.curve.back().x()>s.through;
        // The last preview already covers the newly elapsed bucket. Keep
        // that point selectable through the frame before the next feed poll.
        if (window.through==s.through) {
            if (livePoint && !window.preview) return nullptr;
        } else if (!livePoint || window.through!=s.through+s.timeframe) return nullptr;
    }
    return &s;
}

uint64_t DrawingMailbox::hit(QPointF at) const {
    if (hidden) return 0;
    auto touches=[&](const Drawing& d) {
        const auto* result=study(d);
        return drawingHit(d,camera,at) || (result && studyHit(*result,camera,at));
    };
    if (draft && touches(*draft)) return draft->id;
    if (active) for (auto it=active->rbegin();it!=active->rend();++it) {
        if (draft && draft->id==it->id) continue;
        if (touches(*it)) return it->id;
    }
    return 0;
}

bool DrawingMailbox::edit(uint64_t id) {
    if (hidden || (draft && draft->id==id)) return false;
    accept();
    if (!id || !active) return true;
    auto i=indexOf(id);
    if (i>=active->size()) return true;
    draft=active->at(i);
    editing=true;
    ++revision;
    return true;
}

bool DrawingMailbox::startDrag(QPointF at) {
    if (hidden || !draft || draft->locked || !camera.valid) return false;
    const auto h=drawingHandles(*draft,camera);
    int handle=-1;
    double distance=9;
    for (int i=0;i<h.count;++i) {
        const double d=QLineF(at,h.points[i]).length();
        // A range on one candle or at one price stacks its handles in pairs. Its two ends come first.
        const bool tie=d==distance && !(draft->tool==DrawingTool::Range && handle>=0);
        if (d<distance || tie) { handle=i; distance=d; }
    }
    if (handle<0 && (!editing || hit(at)!=draft->id)) return false;
    drag_=Drag{*draft,at,drawingWorld(camera,at),handle};
    return true;
}

void DrawingMailbox::dragTo(QPointF at) {
    if (!drag_ || !camera.valid) return;
    auto& drag=*drag_;
    if (!drag.moved && QLineF(at,drag.press).length()<=2) return;
    drag.moved=true;
    auto delta=drawingWorld(camera,at)-drag.world;
    if (isStudy(draft->tool)) delta.setY(0);
    if (draft->tool==DrawingTool::Level) {
        delta.setX(0);
        draft->levelStep=priceLevelStep(camera,unit);
    }
    const auto a=drag.start.a, z=drag.start.z;
    if (isPosition(draft->tool) && drag.handle>=0) {
        auto entry=a, target=z;
        double stop=drag.start.stop().y();
        if (drag.handle==0) entry+=delta;
        if (drag.handle==1) target+=delta;
        if (drag.handle==2) { target.rx()+=delta.x(); stop+=delta.y(); }
        if (!draft->setPosition(entry,target,stop)) return;
        draft->rebuild();
        ++revision;
        return;
    }
    switch (drag.handle) {
    case 0: draft->a=a+delta; break;
    case 1: draft->z=z+delta; break;
    case 2: draft->a.setY(a.y()+delta.y()); draft->z.setX(z.x()+delta.x()); break;
    case 3: draft->a.setX(a.x()+delta.x()); draft->z.setY(z.y()+delta.y()); break;
    default:
        draft->translation=drag.start.translation+delta;
        draft->a=a+delta;
        draft->z=z+delta;
        break;
    }
    if (drag.handle>=0 && isStudy(draft->tool)) {
        draft->studyTimes=std::pair{draft->a.x()-draft->translation.x(),draft->z.x()-draft->translation.x()};
    } else if (drag.handle>=0) keepBounds();
    draft->rebuild();
    ++revision;
}

void DrawingMailbox::keepBounds() {
    const auto& start=drag_->start;
    if (draft->a==start.a && draft->z==start.z) draft->resizedBounds=start.resizedBounds;
    else draft->resizedBounds=std::pair{draft->a-draft->translation,draft->z-draft->translation};
}

std::optional<QPointF> DrawingMailbox::movedCorner() const {
    if (!drag_ || !drag_->moved || drag_->handle<0 || !draft || isStudy(draft->tool) || isPosition(draft->tool)) return {};
    const auto a=draft->a, z=draft->z;
    switch (drag_->handle) {
    case 0: return a;
    case 1: return z;
    case 2: return QPointF(z.x(),a.y());
    default: return QPointF(a.x(),z.y());
    }
}

bool DrawingMailbox::moveCorner(QPointF to) {
    if (!movedCorner()) return false;
    auto a=draft->a, z=draft->z;
    switch (drag_->handle) {
    case 0: a=to; break;
    case 1: z=to; break;
    case 2: z.setX(to.x()); a.setY(to.y()); break;
    default: a.setX(to.x()); z.setY(to.y()); break;
    }
    // A range can cover one candle or one price. A shape needs both extents.
    const bool ends=draft->tool==DrawingTool::Line || draft->tool==DrawingTool::Range;
    if (ends ? a==z : a.x()==z.x() || a.y()==z.y()) return false;
    draft->a=a;
    draft->z=z;
    keepBounds();
    draft->rebuild();
    ++revision;
    return true;
}

void DrawingMailbox::endDrag(bool cancel) {
    if (!drag_) return;
    if (cancel) draft=std::move(drag_->start);
    drag_.reset();
    ++revision;
}
}
