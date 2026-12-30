#pragma once
#include <QObject>
#include <array>
#include <functional>
#include <optional>
#include <utility>

namespace chart {
class ChartViewController;
class IChartEnvironment;

// Arrows and Shift+WASD on a time axis. A press moves one step at once: one displayed bar, or a
// small part of the height. A key still down after kHoldDelayMs moves the view at a constant speed
// measured from the frame clock, so neither the frame rate nor the system's key repeat sets it.
// Only a press that this policy saw can move the view: a repeat of a key it does not hold is
// swallowed. The release, a lost keyboard or any other command stops it with no movement after.
class KeyboardPan : public QObject {
    Q_OBJECT
public:
    static constexpr qint64 kHoldDelayMs = 200;
    static constexpr qint64 kMaxStepMs = 50; // a stalled frame does not jump the picture
    static constexpr double kWidthsPerSec = 0.6;
    static constexpr double kHeightsPerSec = 0.5;
    static constexpr double kPriceStepFrac = 0.05; // of the plot's height

    KeyboardPan(ChartViewController& controller, IChartEnvironment& environment);
    // Whether the plot still owns the keyboard, asked before every movement.
    void setOwnsKeys(std::function<bool()> ownsKeys) { ownsKeys_ = std::move(ownsKeys); }
    // Both return whether the key belongs to panning (the caller accepts the event).
    bool press(int key, Qt::KeyboardModifiers modifiers, bool autoRepeat);
    bool release(int key, bool autoRepeat);
    void stop();
    bool moving() const;
    void advance(qint64 nowMs);

signals:
    void polishRequested();

private:
    enum Source : unsigned { Arrow = 1, Letter = 2 };
    struct Binding { int direction; Source source; };
    struct Hold {
        unsigned keys = 0; // Source bits: an arrow and its letter can be down together
        qint64 sinceMs = -1; // the first frame after the press
    };
    static std::optional<Binding> binding(int key);
    bool available() const;
    void letGo(int direction, unsigned keys);
    void step(int direction);
    ChartViewController& controller_;
    IChartEnvironment& environment_;
    std::function<bool()> ownsKeys_ = [] { return true; };
    std::array<Hold, 4> holds_{};
    double carryX_ = 0, carryY_ = 0; // device pixels not moved yet
    qint64 lastMs_ = -1;
};
} // namespace chart
