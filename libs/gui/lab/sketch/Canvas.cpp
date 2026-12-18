#include "Canvas.hpp"
#include <QMouseEvent>
#include <QResizeEvent>
#include <algorithm>
#include <cmath>

namespace sketch {
namespace {
Point point(QPointF p) { return {p.x(), p.y()}; }
}

Canvas::Canvas(QWidget* parent) : QWidget(parent) {
    setMinimumSize(480, 380);
    setMouseTracking(true);
    setCursor(Qt::CrossCursor);
    setFocusPolicy(Qt::StrongFocus);
    timer_.setTimerType(Qt::PreciseTimer);
    timer_.setInterval(16);
    connect(&timer_, &QTimer::timeout, this, &Canvas::tick);
}

QRect Canvas::plot() const { return rect().adjusted(0, 0, -78, -34); }

void Canvas::notify() {
    update();
    if (changed) changed();
}

void Canvas::cancel() {
    if (intent_.state() == Intent::Pan) pan_ = initialPan_;
    intent_.cancel();
    pending_ = {};
    replay_ = false;
    timer_.stop();
    setCursor(Qt::CrossCursor);
    update();
}

bool Canvas::event(QEvent* event) {
    if (event->type() == QEvent::Leave && intent_.state() == Intent::Idle) {
        cursor_ = {-1,-1};
        update();
    }
    if (event->type() == QEvent::UngrabMouse || event->type() == QEvent::WindowDeactivate ||
        event->type() == QEvent::Hide) cancel();
    return QWidget::event(event);
}

void Canvas::resizeEvent(QResizeEvent* e) {
    cancel();
    if (e->oldSize().width()>78) pan_ *= double(plot().width())/(e->oldSize().width()-78);
    QWidget::resizeEvent(e);
}

void Canvas::centerChart() {
    cancel();
    pan_ = 0;
    update();
}

void Canvas::clear() {
    cancel();
    record_ = {};
    result_ = {};
    demo_ = saved_ = false;
    notify();
}

void Canvas::choose(Tool kind) {
    if (!hasStroke()) return;
    selected_ = kind;
    notify();
}

void Canvas::reclassify() {
    if (hasStroke()) choose(interpret(result_.choice(threshold), record_.stroke));
}

void Canvas::finish(Recording recording, bool isDemo) {
    cancel();
    record_ = std::move(recording);
    result_ = analyze(record_.stroke);
    saved_ = false;
    demo_ = isDemo;
    pan_ = record_.pan * plot().width() / record_.width;
    reclassify();
}

void Canvas::replay() {
    if (!hasStroke()) return;
    cancel();
    pan_ = record_.pan * plot().width() / record_.width;
    clock_.restart();
    replay_ = true;
    timer_.start();
    update();
}

void Canvas::review(const Recording& recording) {
    finish(recording, false);
    markSaved(recording.intended);
    replay();
}

void Canvas::mousePressEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton || !plot().contains(e->position().toPoint())) return;
    cancel();
    clock_.restart();
    initialPan_ = pan_;
    start_ = cursor_ = e->position();
    intent_.begin(point(start_), holdMs, slop);
    pending_.stroke.push_back({point(start_), 0});
    pending_.width = plot().width();
    pending_.height = plot().height();
    pending_.pan = pan_;
    pending_.holdMs = holdMs;
    pending_.threshold = threshold;
    timer_.start();
    update();
}

void Canvas::panBy(QPointF offset) {
    pan_ = std::clamp(initialPan_+offset.x(),-3.*width(),3.*width());
}

void Canvas::advance(QPointF p) {
    if (intent_.state() == Intent::Idle) return;
    const int elapsed = int(clock_.elapsed());
    const auto state = intent_.update(point(p), elapsed);
    if (state == Intent::Pan) {
        setCursor(Qt::ClosedHandCursor);
        panBy(p-start_);
        timer_.stop();
    } else if (state == Intent::Draw) {
        timer_.stop();
        const auto area = plot();
        Point pos{std::clamp(p.x(), 0., double(area.width())), std::clamp(p.y(), 0., double(area.height()))};
        const auto last = pending_.stroke.back().pos;
        if (pending_.stroke.size() >= 32768 || elapsed > 300000) {
            cancel();
            return;
        }
        if (last.x != pos.x || last.y != pos.y)
            pending_.stroke.push_back({pos, std::max(0, elapsed - pending_.holdMs)});
    }
    update();
}

void Canvas::mouseMoveEvent(QMouseEvent* e) {
    cursor_ = e->position();
    advance(cursor_);
    update();
}

void Canvas::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton || intent_.state() == Intent::Idle) return;
    advance(e->position());
    if (intent_.state() == Intent::Draw) {
        auto result = analyze(pending_.stroke);
        if (result.diagonal >= 8) {
            pending_.predicted = interpret(result.choice(pending_.threshold), pending_.stroke);
            auto record = std::move(pending_);
            cancel();
            received(std::move(record),std::move(result));
            return;
        }
    }
    intent_.cancel();
    cancel();
}

void Canvas::received(Recording record, Analysis result) {
    record_ = std::move(record);
    result_ = std::move(result);
    saved_ = demo_ = false;
    reclassify();
}

void Canvas::tick() {
    if (replay_) {
        if (clock_.elapsed() >= record_.stroke.back().ms + 120) cancel();
    } else if (intent_.state() == Intent::Pending) {
        advance(start_);
    }
    update();
}

// Deliberately uneven synthetic paths for exploring the fit before collecting samples.
void Canvas::example(Tool kind) {
    Path path;
    switch (kind) {
    case Tool::Line: path = {{.14,.7},{.24,.64},{.39,.575},{.55,.43},{.71,.36},{.84,.26}}; break;
    case Tool::Box: path = {{.29,.27},{.63,.25},{.69,.265},{.68,.63},{.66,.69},{.28,.67},{.29,.25}}; break;
    case Tool::Ellipse:
        for (int i = 0; i < 44; ++i) {
            const double a = .145 * i;
            path.push_back({.48 + .215 * std::cos(a) + .009 * std::sin(4*a), .48 + .23 * std::sin(a)});
        }
        break;
    default:
        path = {{.22,.26},{.38,.261},{.52,.28},{.73,.27},{.74,.4},{.729,.63},{.732,.72},{.55,.71},{.39,.73}};
        if (kind == Tool::Extension) {
            std::reverse(path.begin(), path.end());
            for (auto& p : path) p.y = .43 + (p.y - .26) * .73;
        }
    }
    Recording demo;
    demo.width = plot().width();
    demo.height = plot().height();
    int ms = 0;
    Point last{};
    for (auto pt : path) {
        pt.x *= demo.width;
        pt.y *= demo.height;
        const int steps = demo.stroke.empty() ? 1 : int(std::hypot(pt.x-last.x, pt.y-last.y) / 6) + 1;
        for (int i = 1; i <= steps; ++i) {
            const double f = double(i) / steps;
            demo.stroke.push_back({{std::lerp(last.x, pt.x, f) + 1.1*std::sin(ms*.02),
                                    std::lerp(last.y, pt.y, f) + 1.6*std::sin(ms*.031)}, ms});
            ms += 9;
        }
        last = pt;
    }
    demo.intended = demo.predicted = kind;
    finish(std::move(demo), true);
}
} // namespace sketch
