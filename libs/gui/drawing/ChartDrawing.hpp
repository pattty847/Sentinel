#pragma once
#include "drawing/DateRange.hpp"
#include "drawing/Geometry.hpp"
#include "render/TimeAxisMapping.hpp"
#include <QString>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace chart {
enum class DrawingTool { Line, Box, Ellipse, Retracement, Extension, Ink, Long, Short, Vwap, Profile, Level, Range };
inline bool isStudy(DrawingTool t) { return t==DrawingTool::Vwap || t==DrawingTool::Profile; }
inline bool isPosition(DrawingTool tool) { return tool==DrawingTool::Long || tool==DrawingTool::Short; }
inline constexpr unsigned drawingColors[]{0xffc46a,0x8ac4ff,0x66e2ba,0xff8578,0xc4a4ff,0xeef3fa};
struct GestureSource {
    QPointF first, last, upper, lower, fibStart, fibEnd;
    QPointF fallbackSpan;
    std::vector<QPointF> ink;
    std::vector<DrawingTool> options;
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
    bool heavy = false, dashed = false, locked = false, magnet = false;
    // Derived endpoint pairs in epoch milliseconds and price. Never edited directly.
    std::vector<QPointF> segments;
    void rebuild();
    void choose(DrawingTool next);
    bool operator==(const Drawing&) const = default;
};
Drawing recognizeDrawing(const sketch::Stroke&, const TimeAxisMapping&);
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
    struct Ruler { QPointF startWorld, pointer; RangeStats stats; };
    std::optional<Ruler> ruler;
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
    std::optional<int> endDrag(bool cancel);
    bool dragging() const { return drag_.has_value(); }
private:
    size_t indexOf(uint64_t) const;
    uint64_t next_ = 1;
    int color_ = 0;
    struct Drag { Drawing start; QPointF press, world; int handle; bool moved = false; };
    std::optional<Drag> drag_;
};
}
