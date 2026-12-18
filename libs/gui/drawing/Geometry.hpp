#pragma once

#include <array>
#include <vector>

namespace sketch {
struct Point {
    double x, y;
};
struct Sample {
    Point pos;
    int ms;
};
using Stroke = std::vector<Sample>;
using Path = std::vector<Point>;
enum class Shape { Line, Ellipse, Box, Bracket, Ink };
struct Fit {
    Shape shape;
    double score; // Geometric similarity from 0 to 100, not a probability.
    Path path;
    double outlineLoss = 0, lengthLoss = 0, gapLoss = 0;
    bool eligible = false;
};
struct Analysis {
    Path even;
    std::array<Fit, 4> ranked;
    double length, gap, diagonal;
    Shape choice(double threshold) const;
    const Fit& fit(Shape shape) const;
};
Analysis analyze(const Stroke& stroke);

class Intent {
public:
    enum State { Idle, Pending, Pan, Draw };
    void begin(Point at, int holdMs, double slop);
    State update(Point at, int elapsedMs);
    void cancel() { state_ = Idle; }
    State state() const { return state_; }
private:
    State state_ = Idle;
    Point origin_{};
    int hold_ = 0;
    double tolerance_ = 0;
};
} // namespace sketch
