#pragma once
#include "drawing/DateRange.hpp"
#include "drawing/Geometry.hpp"
#include "render/TimeAxisMapping.hpp"
#include <QString>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace chart {
struct FootprintCoverage;
enum class DrawingTool { Line, Box, Ellipse, Retracement, Extension, Ink, Long, Short, Vwap, Profile, Level, Range };
inline bool isStudy(DrawingTool t) { return t==DrawingTool::Vwap || t==DrawingTool::Profile; }
inline bool isPosition(DrawingTool tool) { return tool==DrawingTool::Long || tool==DrawingTool::Short; }
inline constexpr unsigned drawingColors[]{0xffc46a,0x8ac4ff,0x66e2ba,0xff8578,0xc4a4ff,0xeef3fa};
struct GestureSource {
    QPointF first, last, upper, lower, fibStart, fibEnd;
    QPointF fallbackSpan;
    std::vector<QPointF> ink;
    std::vector<DrawingTool> options;
    // The candle prices the ends were released on. Only a line uses them: the stroke, its
    // recognition and every other tool keep the raw ends above.
    std::optional<QPointF> snappedFirst, snappedLast;
};
// Stored before whole-mark translation, independent of the direction and of
// ordinary shape bounds. Switching through Ink keeps the three edited levels.
struct Position {
    QPointF entry;
    double endTime=0, reward=0, risk=0;
    bool operator==(const Position&) const = default;
};
struct Drawing {
    uint64_t id = 0;
    DrawingTool tool = DrawingTool::Line;
    std::shared_ptr<const GestureSource> source;
    QPointF a, z;
    // A handle resize overrides fitted shape bounds, never the source ink.
    // Whole-mark translation applies to both, including after a tool switch.
    QPointF translation;
    std::optional<std::pair<QPointF,QPointF>> resizedBounds;
    std::optional<Position> position;
    std::optional<std::pair<double,double>> studyTimes;
    QPointF stop() const;
    bool setPosition(QPointF entry, QPointF target, double stopPrice);
    double levelStep = .01;
    int color = 0;
    bool heavy = false, dashed = false, locked = false;
    // Derived endpoint pairs in epoch milliseconds and price. Never edited directly.
    std::vector<QPointF> segments;
    void rebuild();
    void choose(DrawingTool next);
    bool operator==(const Drawing&) const = default;
};
// `first` and `last`: the candle prices under the stroke's ends, when the pointer magnet took them.
Drawing recognizeDrawing(const sketch::Stroke&, const TimeAxisMapping&, std::optional<QPointF> first={},
                         std::optional<QPointF> last={});
QPointF projectDrawing(const TimeAxisMapping&, QPointF);
QPointF drawingWorld(const TimeAxisMapping&, QPointF);
struct DrawingHandles {
    std::array<QPointF,4> points{};
    int count = 0;
};
DrawingHandles drawingHandles(const Drawing&, const TimeAxisMapping&);
bool drawingHit(const Drawing&, const TimeAxisMapping&, QPointF);

// The first bucket after the visible closed midpoints and the optional
// extra bucket needed to clip a segment or draw a live preview.
struct VwapWindow {
    int64_t through=0, to=0;
    bool preview=false;
    bool operator==(const VwapWindow&) const = default;
};
VwapWindow vwapWindow(double right,int64_t now,int64_t tf);

struct StudyResult {
    QString message;
    int64_t timeframe=0, through=0;
    std::vector<QPointF> curve;
    // A fully covered offscreen neighbor is for clipping only. The readout
    // and analytical curve still end at the last visible value.
    std::optional<QPointF> bracket;
    bool provisional=false;
    size_t pointCount() const { return curve.size()+size_t(bracket.has_value()); }
    const QPointF& point(size_t i) const { return i<curve.size() ? curve[i] : *bracket; }
    std::vector<QRectF> bins;
    int poc=-1;
    bool operator==(const StudyResult&) const = default;
};
bool studyHit(const StudyResult&,const TimeAxisMapping&,QPointF);

// The GUI writes between syncs. Render sync reads in place with the GUI blocked.
struct DrawingMailbox {
    using Collection = std::vector<Drawing>;
    struct Change {
        size_t index;
        std::optional<Drawing> before, after;
        Collection beforeClear; // A nonempty snapshot is one undo step, including original stacking order.
    };
    struct Book {
        Collection marks;
        std::deque<Change> history;
        size_t cursor = 0;
        void apply(const Change&, bool forward);
        void push(Change);
    };
    std::map<QString,Book> symbols;
    Book* book = nullptr;
    const Collection* active = nullptr;
    std::optional<Drawing> draft;
    bool editing = false, hidden = false;
    // A Shift drag in progress. Release places it as a Range unless marks are hidden.
    struct Ruler {
        QPointF startWorld, pointer;
        RangeStats stats;
        std::optional<QPointF> snapped{}; // the candle price the end takes instead of the pointer
        bool anchored=false;            // the start took one
        QPointF end(const TimeAxisMapping& m) const { return snapped ? *snapped : drawingWorld(m,pointer); }
        QPointF endOnScreen(const TimeAxisMapping& m) const { return snapped ? projectDrawing(m,*snapped) : pointer; }
    };
    std::optional<Ruler> ruler;
    // The pointer magnet of this chart. It changes only points placed or dragged while on.
    // Its strength outlives a switch off.
    bool magnet = false, magnetStrong = false;
    // The candle price a press or release takes now (a ring), and the one a held stroke began on.
    std::optional<QPointF> snap, strokeStart;
    // Set at sync while the frame draws candles as spines beside footprint cells, off their midpoint.
    const FootprintCoverage* spines=nullptr;
    uint64_t spineRevision=0;
    // Called at sync, with the GUI blocked, when the drawn camera or the spines changed under the
    // magnet. It may only queue work for the GUI thread.
    std::function<void()> viewMoved;
    sentinel::PriceDisplayUnit unit;
    // Measured on the GUI thread from one candle query per range. Render only reads them.
    std::map<uint64_t,RangeStats> ranges;
    double instrumentTick=0; // 0 means unknown. Never the heatmap row.
    std::string volumeUnit;
    sketch::Stroke preview;
    TimeAxisMapping camera, pressCamera;
    int64_t now=0;
    std::map<uint64_t,StudyResult> studies;
    const StudyResult* study(const Drawing&) const;
    QPointF toPress(QPointF at) const;
    QPointF fromPress(sketch::Point p) const;
    // The line a held stroke would leave, while an end is on a candle price and the stroke is
    // plainly straight. Empty otherwise: the ink itself is then the preview.
    std::optional<std::pair<QPointF,QPointF>> snappedLine() const;
    uint64_t revision = 0;
    void select(const QString& symbol);
    bool placeLevel(double price);
    bool placeRange(QPointF start,QPointF end);
    size_t unlockedCount() const;
    bool clearUnlocked();
    void finishStroke();
    void accept();
    void discard();
    bool remove();
    bool undo();
    bool redo();
    uint64_t hit(QPointF) const;
    bool edit(uint64_t);
    bool startDrag(QPointF);
    void dragTo(QPointF);
    void endDrag(bool cancel);
    // The corner a drag has moved, of a mark whose corners can take a candle price.
    std::optional<QPointF> movedCorner() const;
    // Puts that corner on `to` and keeps the opposite one. False, unchanged: the mark would collapse.
    bool moveCorner(QPointF to);
    bool dragging() const { return drag_.has_value(); }
private:
    size_t indexOf(uint64_t) const;
    void keepBounds();
    uint64_t next_ = 1;
    int color_ = 0;
    struct Drag { Drawing start; QPointF press, world; int handle; bool moved = false; };
    std::optional<Drag> drag_;
};
}
