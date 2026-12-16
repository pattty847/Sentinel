#pragma once
#include "Recording.hpp"
#include <memory>
#include "render/TimeAxisMapping.hpp"
#include <QPointF>
#include <QPolygonF>
#include <optional>

namespace sketch {

enum class Form { Line, Ray, Extended, Horizontal, Ellipse, Box, Retracement, Extension, Ink,
                  HorizontalRay, Vertical, Range, Channel, TrendFib, Long, Short, Pattern, Vwap, Profile, Note };
enum class Link { Fixed, CandleHigh, CandleLow, SessionHigh, SessionLow, Poc, Vah, Val };
enum class Magnet { Off, Weak, Strong };
QString linkTitle(Link link);
struct Pair { QPointF a, z; }; // UTC milliseconds, instrument price

QString title(Form form);

struct Source {
    Pair line, box, fib;
    QPolygonF ink;
    std::vector<Form> options;
};

enum class Adjustment { Weight, Snap, Dash, Lock };

struct Mark {
    std::shared_ptr<const Source> source;
    Form form;
    int color;
    bool heavy = false, snapped = false, dashed = false, locked = false;
    QPointF a, z, c;
    Link link = Link::Fixed;
    int interval = 5;
    QString text;
    bool hidden = false;
    bool operator==(const Mark&) const = default;
};

// Preview choices live outside history. Only accepting an actual change
// creates an undo step. Revisions share the immutable gesture samples.
class Sheet {
public:
    using Marks = std::vector<Mark>;
    const Marks& marks() const { return history_[index_]; }
    const Mark* preview() const { return pending_ ? &*pending_ : nullptr; }
    int editing() const { return editing_; }
    int visibleCount() const { return int(marks().size()) + (pending_ && editing_<0 ? 1 : 0); }
    const Mark& visible(int i) const {
        return i==editing_ || i==int(marks().size()) ? *pending_ : marks()[i];
    }
    bool canUndo() const { return pending_ || index_ > 0; }
    bool canRedo() const { return !pending_ && index_+1 < history_.size(); }
    void start(Recording record, Analysis analysis, const TimeAxisMapping& mapping = {},
               std::optional<Form> tool = {});
    Mark* draft() { return pending_ ? &*pending_ : nullptr; }
    void restore(Marks marks);
    void duplicate(int i);
    void hide(int i);
    size_t revision() const { return revision_; }
    void edit(int i);
    void choose(Form form);
    void cycle(int step);
    void tint(int index);
    void toggle(Adjustment adjustment);
    void accept();
    void discard();
    void remove();
    void clear();
    void undo();
    void redo();
private:
    void push(Marks marks);
    std::vector<Marks> history_{Marks{}};
    size_t index_ = 0, revision_ = 0;
    int editing_ = -1;
    int color_ = 0;
    std::optional<Mark> pending_;
};

class Countdown {
public:
    void begin(int ms) { total_ = remaining_ = ms; paused_ = false; }
    void pause(bool value) { paused_ = value; }
    bool advance(int elapsedMs);
    double fraction() const { return double(remaining_)/total_; }
private:
    int total_ = 1, remaining_ = 0;
    bool paused_ = false;
};
} // namespace sketch
