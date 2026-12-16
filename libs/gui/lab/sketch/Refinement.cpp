#include "Market.hpp"
#include <algorithm>

namespace sketch {
QString title(Form form) {
    switch (form) {
    case Form::Line: return "Trend line";
    case Form::Ray: return "Ray";
    case Form::Extended: return "Extended line";
    case Form::Horizontal: return "Horizontal";
    case Form::Ellipse: return "Ellipse";
    case Form::Box: return "Rectangle";
    case Form::Retracement: return "Retracement";
    case Form::Extension: return "Extension";
    case Form::Ink: return "Brush";
    case Form::HorizontalRay: return "Horizontal ray";
    case Form::Vertical: return "Vertical line";
    case Form::Range: return "Date and price range";
    case Form::Channel: return "Parallel channel";
    case Form::TrendFib: return "Trend-based Fib extension";
    case Form::Long: return "Long position";
    case Form::Short: return "Short position";
    case Form::Pattern: return "Bars pattern";
    case Form::Vwap: return "Anchored VWAP";
    case Form::Profile: return "Fixed range volume profile";
    case Form::Note: return "Note";
    }
    return {};
}

namespace {
std::vector<Form> interpretations(const Recording& rec, const Analysis& analysis) {
    std::vector<Form> out;
    auto add = [&](Form f) {
        if (std::find(out.begin(),out.end(),f) == out.end()) out.push_back(f);
    };
    auto propose = [&](Shape shape) {
        switch (shape) {
        case Shape::Line: add(Form::Line); break;
        case Shape::Box: add(Form::Box); break;
        case Shape::Ellipse: add(Form::Ellipse); break;
        case Shape::Bracket:
            add(interpret(shape,rec.stroke) == Tool::Retracement ? Form::Retracement : Form::Extension);
            break;
        case Shape::Ink: add(Form::Ink); break;
        }
    };
    const Shape primary = analysis.choice(rec.threshold);
    propose(primary);
    if (primary == Shape::Line) {
        add(Form::Ray);
        add(Form::Extended);
        add(Form::Horizontal);
        add(Form::HorizontalRay);
    } else {
        for (const auto& candidate : analysis.ranked) {
            if (candidate.eligible && (candidate.score > 0 || candidate.shape == Shape::Box))
                propose(candidate.shape);
        }
        if (analysis.fit(Shape::Ellipse).eligible) add(Form::Ellipse);
        if (analysis.fit(Shape::Bracket).eligible) {
            add(Form::Retracement);
            add(Form::Extension);
        }
    }
    add(Form::Ink);
    return out;
}
} // namespace

void Sheet::start(Recording record, Analysis analysis, const TimeAxisMapping& mapping,
                  std::optional<Form> tool) {
    accept();
    auto source = std::make_shared<Source>();
    auto& forms = source->options;
    forms = interpretations(record,analysis);
    if (tool) {
        std::erase(forms,*tool);
        forms.insert(forms.begin(),*tool);
        if (forms.size()>6) forms.erase(forms.begin()+5);
    }
    const auto first=forms.front();
    if (first==Form::Box || first==Form::Range || first==Form::Profile || first==Form::Long || first==Form::Short) {
        forms={first};
        for (auto f : {Form::Box,Form::Range,Form::Profile,Form::Long,Form::Short,Form::Ink})
            if (f!=first) forms.push_back(f);
    } else if (first==Form::Retracement || first==Form::Extension || first==Form::TrendFib) {
        forms={first};
        for (auto f : {Form::Retracement,Form::Extension,Form::TrendFib,Form::Box,Form::Ink})
            if (f!=first) forms.push_back(f);
    }
    const auto view = mapping.valid ? mapping : market::defaultView(record.width,record.height,record.pan);
    for (auto& sample : record.stroke) source->ink << market::world(view,{sample.pos.x,sample.pos.y});
    source->line = {source->ink.front(),source->ink.back()};
    auto fitted = [&](Shape shape) {
        const auto& path = analysis.fit(shape).path;
        if (path.size()<3) return source->line;
        return Pair{market::world(view,{path[0].x,path[0].y}),market::world(view,{path[2].x,path[2].y})};
    };
    source->box = fitted(Shape::Box);
    source->fib = fitted(Shape::Bracket);
    Mark mark{source,forms.front(),color_};
    mark.interval = qRound(view.appendMs/market::minute);
    market::initialize(mark);
    pending_ = mark;
}

void Sheet::restore(Marks marks) {
    discard();
    history_.clear();
    history_.push_back(std::move(marks));
    index_ = 0;
    ++revision_;
}

void Sheet::hide(int i) {
    if (i<0 || i>=int(marks().size())) return;
    auto next = marks();
    next[i].hidden = !next[i].hidden;
    push(std::move(next));
}

void Sheet::duplicate(int i) {
    if (i<0 || i>=int(marks().size())) return;
    auto next = marks();
    auto copy = next[i];
    copy.locked = copy.hidden = false;
    copy.link = Link::Fixed;
    market::shift(copy,{0,50});
    next.push_back(copy);
    push(std::move(next));
}

void Sheet::edit(int i) {
    if (i < 0 || i >= int(marks().size()) || pending_) return;
    pending_ = marks()[i];
    editing_ = i;
}

void Sheet::choose(Form form) {
    if (!pending_ || pending_->locked) return;
    const auto& options = pending_->source->options;
    if (form==pending_->form || std::find(options.begin(),options.end(),form)==options.end()) return;
    const auto old=*pending_;
    pending_->form = form;
    pending_->link = Link::Fixed;
    pending_->snapped = false;
    market::initialize(*pending_);
    if (editing_>=0) {
        auto basis=old;
        market::initialize(basis);
        market::shift(*pending_,old.a-basis.a);
        if (form!=Form::Ink && form!=Form::Long && form!=Form::Short) {
            pending_->a=old.a;
            pending_->z=old.z;
        }
    }
}

void Sheet::cycle(int step) {
    if (!pending_ || pending_->locked) return;
    const auto& options = pending_->source->options;
    const auto current = std::find(options.begin(),options.end(),pending_->form) - options.begin();
    const int n = int(options.size());
    choose(options[(int(current)+step%n+n)%n]);
}

void Sheet::tint(int index) {
    if (pending_ && !pending_->locked && index>=0 && index<6) pending_->color = index;
}

void Sheet::toggle(Adjustment adjustment) {
    if (!pending_ || (pending_->locked && adjustment!=Adjustment::Lock)) return;
    auto& mark = *pending_;
    switch (adjustment) {
    case Adjustment::Weight: mark.heavy = !mark.heavy; break;
    case Adjustment::Snap: mark.snapped = !mark.snapped; break;
    case Adjustment::Dash: mark.dashed = !mark.dashed; break;
    case Adjustment::Lock: mark.locked = !mark.locked; break;
    }
}

void Sheet::push(Marks next) {
    if (next == marks()) return;
    ++revision_;
    history_.resize(index_+1);
    history_.push_back(std::move(next));
    if (history_.size() > 65) history_.erase(history_.begin());
    index_ = history_.size()-1;
}

void Sheet::accept() {
    if (!pending_) return;
    auto next = marks();
    if (editing_ < 0) next.push_back(*pending_);
    else next[editing_] = *pending_;
    color_ = pending_->color;
    discard();
    push(std::move(next));
}

void Sheet::discard() {
    pending_.reset();
    editing_ = -1;
}

void Sheet::remove() {
    if (pending_ && pending_->locked) return;
    if (editing_ < 0) return discard();
    auto next = marks();
    next.erase(next.begin()+editing_);
    discard();
    push(std::move(next));
}

void Sheet::clear() {
    Marks next;
    for (int i=0; i<visibleCount(); ++i)
        if (visible(i).locked) next.push_back(visible(i));
    discard();
    push(std::move(next));
}

void Sheet::undo() {
    if (pending_) discard();
    else if (index_) { --index_; ++revision_; }
}

void Sheet::redo() {
    if (canRedo()) { ++index_; ++revision_; }
}

bool Countdown::advance(int elapsedMs) {
    if (paused_ || !remaining_) return false;
    remaining_ = std::max(0,remaining_-std::max(0,elapsedMs));
    return !remaining_;
}
} // namespace sketch
