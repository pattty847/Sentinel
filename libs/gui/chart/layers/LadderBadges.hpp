#pragma once
// Wall radar text on the chart: one notional badge per wall row or thin-row band,
// right-aligned at the left edge of the ladder zone (LadderLayer.hpp: the zone's bars
// grow left from the price axis edge, so a wall's longest bar ends where its badge
// begins), and up to four arrow pills at the drawn window's edges for the nearest wall
// per side beyond each edge. Every pill lies wholly inside the price pane.
// Render thread (LadderLayer::submitLabels). Glyph templates are taken from the atlas once
// per atlas; a layout composes fixed char buffers, so nothing allocates after the
// constructor's reservations.
//
// The look is a proposal the owner judges live: every number below is a named
// constant for tuning.
#include "render/ChartTextPrimitives.hpp"
#include <QRectF>
#include <QSGGeometry>
#include <QtGui/qrgb.h>
#include <array>
#include <cstdint>
#include <vector>

class ChartTextAtlas;
struct FrameContext;

namespace chart {
struct LadderSnapshot;

constexpr int kMaxBadges = 64;      // strongest row/band badges per frame; the rest are counted
constexpr int kEdgePills = 4;       // [bid|ask] x [top|bottom edge]
constexpr int kBadgeChars = 24;     // longest badge text plus room
constexpr int kMaxBadgeGlyphs = (kMaxBadges + kEdgePills) * kBadgeChars;
constexpr int kArrowFilledVertices = 3, kArrowHollowVertices = 18; // one triangle, three stroke quads
constexpr int kMaxBadgeVertices = kMaxBadges * 6 + kEdgePills * (6 + kArrowHollowVertices);

// Geometry, logical px.
constexpr double kBadgeFontPx = 12;
constexpr double kBadgePadX = 5, kBadgePadY = 2;
constexpr double kPillH = kBadgeFontPx + 2 * kBadgePadY; // thinner rows share bands of this height
constexpr double kBadgeInsetPx = 4;                       // right edge of every pill, left of the ladder zone
constexpr double kEdgeInsetPx = 4;                        // edge pills from the surface's top and bottom
constexpr double kPillGapPx = 2;                          // between stacked edge pills
constexpr double kArrowPx = 8, kArrowGapPx = 4, kArrowStrokePx = 1.5;

// Colours. Text is straight ARGB (the text material); geometry is premultiplied
// (QSGVertexColorMaterial) from the straight values here.
// A hot wall (a recent flicker) keeps its side's hue, lifted toward white.
constexpr QRgb kBidText = qRgba(191, 246, 255, 255);
constexpr QRgb kAskText = qRgba(255, 224, 160, 255);
constexpr QRgb kBidHotText = qRgba(235, 253, 255, 255);
constexpr QRgb kAskHotText = qRgba(255, 243, 214, 255);
// An edge pill's distance from the drawn edge is secondary to the wall's notional:
// the dim text role (text3, about 7:1 on the pill).
constexpr QRgb kDistanceText = qRgba(147, 161, 175, 255);
struct BadgeRgba { uchar r, g, b, a; };
constexpr BadgeRgba kPillBackSrgb{12, 16, 22, 235};
constexpr BadgeRgba kBidArrowSrgb{0, 255, 255, 255};
constexpr BadgeRgba kAskArrowSrgb{255, 200, 0, 255};

// Money in the chart number format (formatChartNumber with '$'), into a caller's buffer
// without a terminator; returns the length. Not finite or not positive: $0.
int formatMoney(double usd, char* out);

struct BadgePill {
    enum Colour : uint8_t { Bid, Ask, BidHot, AskHot };
    QRectF rect; // the background, logical px, on device pixels
    double textLeft = 0, textTop = 0;
    char text[kBadgeChars] = {};
    int length = 0;
    Colour colour = Bid;
    int8_t arrow = 0; // +1 up (wall above), -1 down (below), 0 a row badge
    bool hollow = false; // the side's scan stopped short: a larger wall may lie farther out
    int dimFrom = kBadgeChars; // text from this index (an edge pill's distance) is kDistanceText
};

struct BadgeStats {
    int rowBadges = 0, edgePills = 0, dropped = 0, glyphs = 0;
};

class LadderBadges {
public:
    LadderBadges();
    // Lays out the badges and pills of a drawn snapshot on this frame; nothing when the
    // radar is off or the atlas is not built.
    void layout(const LadderSnapshot& s, const FrameContext& f, const ChartTextAtlas* atlas);
    // Writes backgrounds and arrows (at most kMaxBadgeVertices); returns the count.
    int writeGeometry(QSGGeometry::ColoredPoint2D* v) const;
    const std::vector<ChartGlyphInstance>& glyphs() const { return glyphs_; }
    const std::vector<BadgePill>& pills() const { return pills_; }
    const BadgeStats& stats() const { return stats_; }
    size_t capacityBytes() const; // tests

private:
    struct UnitGlyph {
        float left = 0, top = 0, width = 0, height = 0, advance = 0;
        QRectF uv;
        bool ink = false;
    };
    bool prepareAtlas(const ChartTextAtlas* atlas);
    double textWidth(const BadgePill& p) const;
    void placeEdges(const LadderSnapshot& s, const FrameContext& f, bool bottomEdge);
    void placeRows(const LadderSnapshot& s, const FrameContext& f);
    void prepareRows(const LadderSnapshot& s, const FrameContext& f);
    bool overlapsRow(int index, double rowHeight, double spacing) const;
    bool placeRow(const LadderSnapshot& s, const FrameContext& f, int index);
    void finishPill(BadgePill& p, double right, double top, double dpr);
    static double pillRight(const FrameContext& f);
    void compose(const BadgePill& p);
    std::array<UnitGlyph, 128> unit_{};
    const ChartTextAtlas* atlas_ = nullptr;
    qint64 atlasKey_ = 0;
    double scale_ = 0, boxH_ = 0;
    struct RowCandidate { int index = 0, band = 0; double usd = 0; };
    std::vector<RowCandidate> candidates_;
    std::vector<uint8_t> occupiedBands_;
    std::vector<int> selectedRows_;
    std::vector<BadgePill> pills_;
    std::vector<ChartGlyphInstance> glyphs_;
    BadgeStats stats_;
};
} // namespace chart
