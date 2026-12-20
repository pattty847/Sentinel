#pragma once
#include "ChartRaster.hpp"

#include "ChartTextPrimitives.hpp"
#include "TpoProfileModel.hpp"
#include "chart/core/ChartTextRule.hpp"

#include <QRectF>
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class ChartTextAtlas;
class ChartTextNode;
class QQuickWindow;
class QSGClipNode;
class QSGGeometryNode;
class QSGNode;
class QSGOpacityNode;
class QSGTransformNode;
// A TPO row's letter baseline (local px) for a cap centre `capMid` px above it: from the row's
// snapped edges on a device pixel at rest (snapY), from its continuous edges while the price
// scale is free, so the letter keeps its place in its cell either way.
double tpoLetterBaseline(double rowTop, double rowHeight, double capMid, bool snapY, double dpr);

/*
 * TpoOverlayRenderer
 *
 * The TPO look of the profile layer (chart/layers/ProfileLayer). Draws one profile per
 * scene session as coloured squares (vertex-colour quads) with MSDF letters on top.
 * Below one device pixel per square, each row blends its occupied periods by coverage.
 * Letters follow the chart text rule (chart/core/ChartTextRule.hpp): all sessions show
 * letters or none, decided once per frame; below the smallest cell that fits a letter
 * at the rule's size with its padding, the coloured profile stays without letters. The
 * style's letter width stays TPO's largest letter (chart::tpoLetterPx); each row's
 * baseline sits on a device pixel measured from the row's snapped top. A new tick or
 * top row (clearSessions) or a hidden overlay forgets the decision.
 *
 * Session split: each row's squares, one period wide, pack left-to-right from the session
 * start in the session's left Style::tpoShare, squeezed only when the longest row would
 * reach the volume histogram drawn in the rest; plus an initial-balance bar, a title block
 * above the profile (its name and numbers) and, where the gap before the session is wide
 * enough, small POC/VAH/VAL labels at the left end of its level lines.
 *
 * Every look comes from tpo::StyleModel (chart/core/TpoStyle.hpp): cell fill,
 * letters, the value-area rule, and the POC/VAH/VAL/IBH/IBL lines. Level lines
 * sit under the cells and reach across the whole session; the newest on-screen
 * session's levels also get tags at the plot's right edge.
 *
 * Geometry lives in per-session layout space relative to the session anchor
 * (session start, the scene's top row). Panning only moves the session's
 * QSGTransformNode; cells and glyphs are rebuilt only when that session's data,
 * the row grouping, the cell size (zoom) or the style change.
 *
 * Input: sessions of the trade-flow engine through setScene(), each a neutral shape (start,
 * end, period, occupied base rows per period) with the engine's fixed-tick levels (which
 * replace ProfileRows' own value area and initial balance) and per-row buy/sell volume.
 *
 * Threading: render thread only, inside the profile layer's updateNodes.
 */
class TpoOverlayRenderer {
public:
    struct Style {
        tpo::StyleModel look = tpo::presetStyle(tpo::Preset::Letters);
        double rowPx = 13.0;    // minimum display row height before rows merge
        double tpoShare = 2.0 / 3.0;  // share of the session for the squares (0..1)
        tpo::Rgba buyColor{38, 166, 154, 255}, sellColor{239, 83, 80, 255};
    };

    // Session split, in squares (period widths): the gap between the TPO's widest row and the
    // histogram slot, and between the histogram's right anchor and the session end.
    static constexpr double kSplitTpoGapSquares = 2.5;
    static constexpr double kSplitEndGapSquares = 4.0;
    // Width the TPO squares may fill: its share of the session minus the gap to the histogram.
    static double splitTpoWidth(double sessionPx, double periodPx, double tpoShare) {
        return std::max(0.0, sessionPx * tpoShare - kSplitTpoGapSquares * periodPx);
    }

    // Title block above a profile: its name, then label/value lines. A value with a tone
    // draws in the buy (+1) or sell (-1) colour.
    struct TitleLine {
        std::string label, value;
        int tone = 0;
        bool operator==(const TitleLine&) const = default;
    };
    struct Title {
        std::string name;
        std::vector<TitleLine> lines;
        bool operator==(const Title&) const = default;
    };
    // Neutral session input of the scene path. Rows are base rows below the scene's top
    // row: base row i is the absolute fixed-tick row L = topAbs - i - 1.
    struct SessionInput {
        int64_t startMs = 0, endMs = 0, periodMs = 0;
        std::vector<std::vector<int>> rowsByPeriod;
        std::optional<tpo::FixedLevels> levels;  // the engine's levels on the fixed tick
        int64_t volumeLowAbs = 0;                // absolute row of buy[0] and sell[0]
        std::vector<double> buy, sell;           // per fixed-tick row
        Title title;
        uint64_t version = 0;                    // differs whenever any field differs
    };
    struct SceneInput {
        double tick = 0.0;   // price of one base row
        int64_t topAbs = 0;  // absolute row just above every session's highest row
        std::vector<std::shared_ptr<const SessionInput>> sessions;  // ascending start
    };
    // Render thread, before render(). Replaces the retained sessions with the scene's; a
    // session whose version is unchanged keeps its built geometry.
    void setScene(const SceneInput& scene);

    TpoOverlayRenderer();
    ~TpoOverlayRenderer();

    // Render thread, before render().
    void setStyle(const Style& style);

    void onRootRebuilt();
    // Render thread, before render(): the chart text rule for the letters.
    void setTextRule(const chart::ChartTextRule& rule) { m_textRule = rule; }

    // World -> screen uses the published frame camera; DPR and per-axis snapping also
    // participate in the cached layout. No integer time-bound conversion.
    void render(QQuickWindow* window,
                QSGNode* parentNode,
                bool drawTpo,
                const ChartTextAtlas& atlas,
                bool atlasReady,
                const chart_raster::RasterCamera& camera, double dpr, bool snapX, bool snapY,
                const QRectF& surfaceBounds);

    // Test access (render thread state, read after render()).
    struct TagView {
        int count = 0;
        std::array<tpo::Level, 5> levels{};
        std::array<double, 5> centreY{};  // chip centres, item coordinates
        int64_t sessionStartMs = 0;
    };
    const TagView& tagsForTest() const { return m_tagView; }
    struct SessionNodes {
        const QSGTransformNode* cells = nullptr;
        const QSGGeometryNode* cellGeometry = nullptr;
        const QSGTransformNode* levels = nullptr;
        const QSGGeometryNode* levelGeometry = nullptr;
        const QSGTransformNode* title = nullptr;
        const QSGGeometryNode* histogram = nullptr;
    };
    SessionNodes sessionNodesForTest(int64_t sessionStartMs) const;
    // Scene sessions: the drawn level lines (ticks, absolute rows) and square width (px).
    struct SessionView {
        tpo::LevelLines lines;
        double cellW = 0.0;
        int group = 0;
        int histogramBars = 0;
        int maxCount = 0;
        // Session-local px: the slot, the leftmost bar start and the leftmost bar end.
        double slotLeft = 0.0, slotRight = 0.0, barsLeft = 0.0, barsRight = 0.0;
        bool title = false;    // the title block fits the session and the pane, and is drawn
        int levelLabels = 0;   // POC/VAH/VAL labels drawn at the lines' left end
        QRectF titleRect;      // item coordinates, as last placed
        std::array<QRectF, 3> labelRects{}; // item coordinates of the drawn labels
    };
    // Item-coordinate top of a title block of height h whose natural top (just above its
    // profile) is `natural`: there when the block fits the pane; otherwise stuck to the nearer
    // pane edge, moved off the POC row [pocTop, pocBottom) when the pane has room on its other
    // side; nullopt when the pane is shorter than the block.
    static std::optional<double> titleTop(double natural, double h, double paneTop, double paneBottom,
                                          double pocTop, double pocBottom);
    // Render thread, before render(): the visible price pane the title and labels must fit
    // (empty: the surface bounds).
    void setPaneBounds(const QRectF& pane) { m_pane = pane; }
    std::optional<SessionView> sessionViewForTest(int64_t sessionStartMs) const;

private:
    struct LayoutKey {
        uint64_t dataVersion = 0;
        int group = 0;
        double cellW = 0.0;
        double cellH = 0.0;
        double dpr = 1.0;
        bool snapX = true, snapY = true;
        tpo::StyleModel look;
        double sessionPx = 0.0;
        bool text = false;
        double textPx = 0.0;
        double tpoShare = 0.0;
        tpo::Rgba buyColor, sellColor;
        bool annotate = false; // text is available: title block and level labels
        qint64 atlasKey = 0;
        bool operator==(const LayoutKey&) const = default;
    };

    struct Session {
        int64_t startMs = 0;
        int64_t endMs = 0;
        int64_t periodMs = 0;
        int periods = 0;
        std::vector<std::vector<int>> rowsByPeriod;
        uint64_t dataVersion = 1;

        tpo::ProfileRows profile;
        uint64_t profileVersion = 0;
        int profileGroup = 0;

        QSGTransformNode* transform = nullptr;
        QSGGeometryNode* cells = nullptr;
        // Level lines and the value-area band, under the cells, anchored at the session start.
        QSGTransformNode* levelTransform = nullptr;
        QSGGeometryNode* levels = nullptr;
        ChartTextNode* lightText = nullptr;
        ChartTextNode* darkText = nullptr;
        int cellCapacity = 0;
        LayoutKey built;
        bool hasBuilt = false;
        double lastTx = 0.0, lastTy = 0.0;
        float textAlpha = 0.0f;
        std::vector<ChartGlyphInstance> lightGlyphs;
        std::vector<ChartGlyphInstance> darkGlyphs;
        std::shared_ptr<const SessionInput> input;
        QSGGeometryNode* histogram = nullptr;  // volume bars, IB bar
        int histogramCapacity = 0;
        int histogramBars = 0;
        double slotLeft = 0.0, slotRight = 0.0, barsLeft = 0.0, barsRight = 0.0;
        // Title block: built with the layout in its own origin, under its own transform, which
        // every frame places inside the pane (titleTop). Text: title, toned value, then label
        // text on light and on dark chips.
        QSGTransformNode* titleTransform = nullptr;
        QSGOpacityNode* titleOpacity = nullptr;
        QSGGeometryNode* titleBackground = nullptr;
        std::array<ChartTextNode*, 4> annotationText{};
        std::array<std::vector<ChartGlyphInstance>, 4> annotationGlyphs;
        bool title = false;
        double titleNatural = 0.0, titleW = 0.0, titleH = 0.0, pocTop = 0.0, pocBottom = 0.0; // session-local px
        QRectF titleRect;
        double titleTx = 0.0, titleTy = 0.0, titleAlpha = -1.0;
        // Level labels: candidates built with the layout (session-local centre y, POC first);
        // the chips drawn are those that fit the pane fully (labelMask), rebuilt when it changes.
        QSGGeometryNode* labels = nullptr;
        int labelCount = 0;
        std::array<tpo::Level, 3> labelLevel{};
        std::array<double, 3> labelY{};
        double labelW = 0.0, labelH = 0.0, labelRight = 0.0;
        unsigned labelMask = ~0u;
        int levelLabels = 0;
        std::array<QRectF, 3> labelRects{};
    };

    struct GroupKey {
        int64_t basePx = -1;
        int64_t pxPerHour = -1;
        uint64_t dataVersions = 0;
        int64_t rowPx = 0;
        size_t sessions = 0;
        bool operator==(const GroupKey&) const = default;
    };

    struct TagKey {
        int count = 0;
        std::array<tpo::Level, 5> levels{};
        std::array<double, 5> ys{};  // line screen y, item coordinates
        int64_t sessionStartMs = 0;
        tpo::StyleModel look;
        QRectF bounds;
        qint64 atlasKey = 0;
        bool operator==(const TagKey&) const = default;
    };

    void ensureProfile(Session& session, int64_t topAbs, int group);
    void rebuildLevels(Session& session, const LayoutKey& key, int64_t topAbs, double basePx);
    void rebuildHistogram(Session& session, const LayoutKey& key, int64_t topAbs, double basePx);
    void rebuildAnnotations(Session& session, const LayoutKey& key, const ChartTextAtlas& atlas,
                            int64_t topAbs, double basePx);
    void rebuildLabels(Session& session, const ChartTextAtlas& atlas);
    void placeAnnotations(Session& session, const ChartTextAtlas& atlas, double tx, double ty, const QRectF& pane);
    double splitCellW(const Session& session, double pxPerMs, const Style& style) const;
    TagKey tagKey(const Session* tagged, const TimeAxisMapping& mapping, bool metrics, const QRectF& bounds) const;
    void updateTags(const ChartTextAtlas& atlas, const TagKey& key);
    int chooseRowGroup(double basePx, double pxPerMs, int64_t topAbs, const Style& style);
    void clearSessions();
    static void forgetSessionNodes(Session& session);
    void dropSessionNodes(Session& session);
    void ensureRoot(QSGNode* parentNode);
    void ensureSessionNodes(Session& session);
    void rebuildSession(Session& session, const LayoutKey& key, const ChartTextAtlas& atlas,
                        double basePx, int64_t topAbs, float textFontPx);
    void appendGlyph(std::vector<ChartGlyphInstance>& out, const ChartTextAtlas& atlas,
                     char letter, float cx, float cy, float scale) const;
    // A period letter at a baseline already on a device pixel; its pen snapped to one too.
    void appendLetter(std::vector<ChartGlyphInstance>& out, const ChartTextAtlas& atlas,
                      char letter, double cx, double baseline, double scale, double dpr) const;

    Style m_style;
    double m_tick = 0.0;     // price of one base row
    int64_t m_sceneTop = 0;  // absolute row just above every session's highest row
    std::map<int64_t, Session> m_sessions;
    QSGNode* m_root = nullptr;
    QSGOpacityNode* m_opacity = nullptr;
    QSGClipNode* m_clip = nullptr;
    QSGNode* m_sessionsRoot = nullptr;
    QSGGeometryNode* m_tagChips = nullptr;
    ChartTextNode* m_tagLight = nullptr;
    ChartTextNode* m_tagDark = nullptr;
    std::vector<ChartGlyphInstance> m_tagLightGlyphs, m_tagDarkGlyphs;
    TagKey m_tagKey;
    TagView m_tagView;
    bool m_hasTags = false;
    QRectF m_clipRect;
    QRectF m_pane;
    GroupKey m_groupKey;
    int m_group = 1;
    chart::ChartTextRule m_textRule;
    chart::ChartTextFit m_textFit;
    std::vector<double> m_rowBuy, m_rowSell;  // histogram scratch, reused
};
