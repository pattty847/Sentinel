#include "Geometry.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace sketch {
namespace {
double distance(Point a, Point b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

double length(const Path& path) {
    double total = 0;
    for (size_t i = 1; i < path.size(); ++i)
        total += distance(path[i - 1], path[i]);
    return total;
}

// Arc length removes the bias from slow corners and fast straightaways.
Path resample(const Path& path) {
    constexpr int steps = 80;
    const double step = length(path) / steps;
    if (step == 0) return {path.front()};
    Path result{path.front()};
    size_t next = 1;
    double start = 0;
    for (int i = 1; i < steps; ++i) {
        const double target = i * step;
        while (next + 1 < path.size() && start + distance(path[next - 1], path[next]) < target) {
            start += distance(path[next - 1], path[next]);
            ++next;
        }
        const auto a = path[next - 1], b = path[next];
        const double t = (target - start) / std::max(1e-12, distance(a, b));
        result.push_back({std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)});
    }
    result.push_back(path.back());
    return result;
}

struct Bounds {
    double l, t, r, b;
    double width() const { return r - l; }
    double height() const { return b - t; }
    Path rectangle() const { return {{l,t}, {r,t}, {r,b}, {l,b}, {l,t}}; }
    Path ellipse() const {
        Path path;
        for (int i = 0; i <= 96; ++i) {
            const double angle = 2 * std::numbers::pi * i / 96;
            path.push_back({l + width() * (1 + std::cos(angle)) / 2,
                            t + height() * (1 + std::sin(angle)) / 2});
        }
        return path;
    }
    Path bracket(Point a, Point z, double spine) const {
        const bool down = a.y < z.y;
        return {{a.x, down ? t : b}, {spine, down ? t : b}, {spine, down ? b : t}, {z.x, down ? b : t}};
    }
};

double deviation(const Path& from, const Path& to) {
    double sum = 0;
    for (const auto p : from) {
        double best = 1e30;
        for (const auto q : to) {
            const double x = p.x - q.x, y = p.y - q.y;
            best = std::min(best, x*x + y*y);
        }
        sum += std::sqrt(best);
    }
    return sum / from.size();
}

// Compare both ways so an unfinished side also counts as a miss. Closed
// outlines may start anywhere. Open strokes must follow the proposed path.
Fit compare(const Analysis& a, Shape shape, Path path, bool eligible = true) {
    const auto model = resample(path);
    if (!eligible || model.size() < 2) return {shape, 0, path};
    double error = 0, gapPenalty = 0;
    if (shape == Shape::Line || shape == Shape::Bracket) {
        for (size_t i = 0; i < model.size(); ++i)
            error += distance(a.even[i], model[i]) / model.size();
    } else {
        error = (deviation(a.even, model) + deviation(model, a.even)) / 2;
        gapPenalty = 0.17 * a.gap / a.diagonal;
    }
    const double excess = std::abs(length(a.even) - length(path)) / length(path);
    // Starting weights for the lab. Distances are fractions of the sketch
    // diagonal so resizing a gesture doesn't change its score.
    Fit fit{shape, 0, std::move(path), 510 * error / a.diagonal, 510 * .12 * excess, 510 * gapPenalty, true};
    fit.score = std::max(0.,100 - fit.outlineLoss - fit.lengthLoss - fit.gapLoss);
    return fit;
}
} // namespace

Analysis analyze(const Stroke& stroke) {
    Analysis a{};
    if (stroke.empty()) return a;
    Path path;
    for (const auto& s : stroke) {
        if (!std::isfinite(s.pos.x) || !std::isfinite(s.pos.y)) return {};
        path.push_back(s.pos);
    }
    a.even = resample(path);
    a.length = length(path);
    const Point first = path.front(), last = path.back();
    a.gap = distance(first, last);
    Bounds box{first.x, first.y, first.x, first.y};
    for (const auto p : a.even) {
        box.l = std::min(box.l, p.x);
        box.r = std::max(box.r, p.x);
        box.t = std::min(box.t, p.y);
        box.b = std::max(box.b, p.y);
    }
    a.diagonal = std::hypot(box.width(), box.height());
    if (a.diagonal < 1) return a;
    a.ranked[0] = compare(a, Shape::Line, {first, last});
    a.ranked[1] = compare(a, Shape::Box, box.rectangle());
    a.ranked[2] = compare(a, Shape::Ellipse, box.ellipse());
    auto bracket = [&](double spine) {
        const double arm = std::min(std::abs(first.x - spine), std::abs(last.x - spine));
        const bool open = arm >= .16 * box.width() && std::abs(first.y - last.y) >= .65 * box.height();
        return compare(a, Shape::Bracket, box.bracket(first, last, spine), open);
    };
    auto left = bracket(box.l), right = bracket(box.r);
    a.ranked[3] = left.score > right.score ? left : right;
    if (std::min(box.width(), box.height()) < 5)
        for (int i = 1; i < 4; ++i) {
            a.ranked[i].score = 0;
            a.ranked[i].eligible = false;
        }
    std::stable_sort(a.ranked.begin(), a.ranked.end(), [](const Fit& l, const Fit& r) {
        return l.score > r.score;
    });
    return a;
}

Shape Analysis::choice(double threshold) const {
    return diagonal >= 8 && ranked.front().eligible && ranked.front().score >= threshold ? ranked.front().shape : Shape::Ink;
}

const Fit& Analysis::fit(Shape shape) const {
    for (const auto& candidate : ranked)
        if (candidate.shape == shape) return candidate;
    throw std::invalid_argument("No fitted outline for this shape");
}

void Intent::begin(Point at, int holdMs, double slop) {
    origin_ = at;
    hold_ = holdMs;
    tolerance_ = slop;
    state_ = holdMs ? Pending : Draw;
}

Intent::State Intent::update(Point at, int elapsedMs) {
    if (state_ != Pending) return state_;
    if (elapsedMs >= hold_) state_ = Draw;
    else if (distance(origin_, at) > tolerance_) state_ = Pan;
    return state_;
}
} // namespace sketch
