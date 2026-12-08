#pragma once
#include "TradeOverlayMapping.hpp"
#include "ChartRaster.hpp"

#include "ChartTextPrimitives.hpp"
#include "TpoProfileModel.hpp"
#include "chart/core/ChartTextRule.hpp"

#include <QByteArray>
#include <QRectF>
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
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
class TpoRootNode;
// A TPO row's letter baseline (local px) for a cap centre `capMid` px above it: from the row's
// snapped edges on a device pixel at rest (snapY), from its continuous edges while the price
// scale is free, so the letter keeps its place in its cell either way.
double tpoLetterBaseline(double rowTop, double rowHeight, double capMid, bool snapY, double dpr);

/*
 * TpoOverlayRenderer
 *
 * Market profile (TPO) overlay. Draws one profile per retained session as
 * coloured letter cells (vertex-colour quads) with MSDF letters on top.
 * Letters follow the chart text rule (chart/core/ChartTextRule.hpp): all sessions show
 * letters or none, decided once per frame; below the smallest cell that fits a letter
 * at the rule's size with its padding, the coloured profile stays without letters. The
 * style's letter width stays TPO's largest letter (chart::tpoLetterPx); each row's
 * baseline sits on a device pixel measured from the row's snapped top. A new grid or
 * session layout (clearSessions) or a hidden overlay forgets the decision.
 *
 *   Split:     each period's letters stay in its own time column
 *              [sessionStart + p*period, +period), aligned with candles.
 *   Collapsed: each row's letters pack left-to-right from the session start
 *              (classic market profile). The profile sticks to the left edge of
 *              the plot while its session is still on screen.
 *
 * Approximate periods (letters the server built from REST candle high/low ranges, not
 * from recorded trades) draw the same cells and letters at kApproximateOpacity.
 *
 * Every look comes from tpo::StyleModel (chart/core/TpoStyle.hpp): cell fill,
 * letters, the value-area rule, and the POC/VAH/VAL/IBH/IBL lines. Level lines
 * sit under the cells and reach across the profile or the whole session; the
 * newest session's levels also get tags at the plot's right edge.
 *
 * Geometry lives in per-session layout space relative to the session anchor
 * (session start, top of the trade grid). Panning only moves the session's
 * QSGTransformNode; cells and glyphs are rebuilt only when that session's data,
 * the row grouping, the cell size (zoom), the layout or the theme change.
 *
 * Input: one neutral session shape (start, end, period, occupied base rows per period).
 * The server wire path fills it from enqueue(); the profile layer hands sessions of the
 * trade-flow engine through setScene(), with the engine's fixed-tick levels (which then
 * replace ProfileRows' own value area and initial balance) and per-row buy/sell volume.
 * Scene sessions use the session split when Style::tpoShare > 0: squares one period wide
 * packed from the session start in its left share, squeezed only when the longest row would
 * reach the volume histogram drawn in the rest, plus an initial-balance bar and a stats box.
 *
 * Threading: enqueue()/setStyle() on the GUI thread; everything else (setScene included) on
 * the render thread inside updatePaintNode.
 */
class TpoOverlayRenderer {
public:
    // Opacity of approximate (REST candle) periods relative to trade-built ones: cell
    // fill and letters alike. The one knob for how "approximate" looks.
    static constexpr double kApproximateOpacity = 0.55;

    struct PendingUpload {
        int x = 0;              // period index within the session
        int gridWidth = 0;      // periods in the session
        int gridHeight = 0;     // trade grid rows
        QByteArray letters;     // one byte per row, '\0' = not visited
        TradeOverlayGrid grid;  // startMs/endMs = session bounds
        int64_t periodMs = 0;
        bool approximate = false;  // letters built from REST candles, not trades
    };

    struct Style {
        tpo::Layout layout = tpo::Layout::Collapsed;
        tpo::StyleModel look = tpo::presetStyle(tpo::Preset::Letters);
        double rowPx = 13.0;    // minimum display row height before rows merge
        int maxSessions = 5;
        // Session split for scene sessions; 0 keeps the classic split/collapsed layouts.
        double tpoShare = 0.0;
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

    // Neutral session input of the scene path. Rows are base rows below the scene's top
    // row: base row i is the absolute fixed-tick row L = topAbs - i - 1.
    struct SessionInput {
        int64_t startMs = 0, endMs = 0, periodMs = 0;
        std::vector<std::vector<int>> rowsByPeriod;
        std::optional<tpo::FixedLevels> levels;  // the engine's levels on the fixed tick
        int64_t volumeLowAbs = 0;                // absolute row of buy[0] and sell[0]
        std::vector<double> buy, sell;           // per fixed-tick row
        std::vector<std::pair<std::string, std::string>> stats; // stats box: label, value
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

    /// Thread-safe enqueue (GUI thread).
    void enqueue(PendingUpload upload);
    /// Thread-safe style change (GUI thread). Applied on the next render.
    void setStyle(const Style& style);
    Style style() const;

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
        bool statsBox = false;
    };
    std::optional<SessionView> sessionViewForTest(int64_t sessionStartMs) const;

private:
    struct LayoutKey {
        uint64_t dataVersion = 0;
        int group = 0;
        double cellW = 0.0;
        double cellH = 0.0;
        double dpr = 1.0;
        bool snapX = true, snapY = true;
        tpo::Layout layout = tpo::Layout::Collapsed;
        tpo::StyleModel look;
        double sessionPx = 0.0;  // session width; when level lines or the split use it
        bool text = false;
        double textPx = 0.0;
        double tpoShare = 0.0;
        tpo::Rgba buyColor, sellColor;
        bool stats = false;
        bool operator==(const LayoutKey&) const = default;
    };

    struct Session {
        int64_t startMs = 0;
        int64_t endMs = 0;
        int64_t periodMs = 0;
        int periods = 0;
        std::vector<std::vector<int>> rowsByPeriod;
        std::vector<char> approximate;  // per period
        uint64_t dataVersion = 1;

        tpo::ProfileRows profile;
        uint64_t profileVersion = 0;
        int profileGroup = 0;

        QSGTransformNode* transform = nullptr;
        QSGGeometryNode* cells = nullptr;
        // Level lines and the value-area band, under the cells. Anchored at the
        // profile (Profile reach) or the session start (Session reach).
        QSGTransformNode* levelTransform = nullptr;
        QSGGeometryNode* levels = nullptr;
        ChartTextNode* lightText = nullptr;
        ChartTextNode* darkText = nullptr;
        // Letters of approximate periods, drawn at kApproximateOpacity.
        ChartTextNode* approxLightText = nullptr;
        ChartTextNode* approxDarkText = nullptr;
        int cellCapacity = 0;
        LayoutKey built;
        bool hasBuilt = false;
        double profileWidthPx = 0.0;
        double lastTx = 0.0, lastTy = 0.0, lastLevelTx = 0.0;
        float textAlpha = 0.0f;
        std::vector<ChartGlyphInstance> lightGlyphs;
        std::vector<ChartGlyphInstance> darkGlyphs;
        std::vector<ChartGlyphInstance> approxLightGlyphs;
        std::vector<ChartGlyphInstance> approxDarkGlyphs;
        // Scene path only.
        std::shared_ptr<const SessionInput> input;
        QSGGeometryNode* histogram = nullptr;  // volume bars, IB bar, stats box
        ChartTextNode* statsText = nullptr;
        int histogramCapacity = 0;
        int histogramBars = 0;
        bool statsBox = false;
        double slotLeft = 0.0, slotRight = 0.0, barsLeft = 0.0, barsRight = 0.0;
        std::vector<ChartGlyphInstance> statsGlyphs;
    };

    struct GroupKey {
        int64_t basePx = -1;
        int64_t pxPerHour = -1;
        uint64_t dataVersions = 0;
        tpo::Layout layout = tpo::Layout::Collapsed;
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
        bool operator==(const TagKey&) const = default;
    };

    void ensureProfile(Session& session, int64_t topAbs, int group);
    void rebuildLevels(Session& session, const LayoutKey& key, int64_t topAbs, double basePx);
    void rebuildHistogram(Session& session, const LayoutKey& key, const ChartTextAtlas& atlas,
                          int64_t topAbs, double basePx);
    double splitCellW(const Session& session, double pxPerMs, const Style& style) const;
    TagKey tagKey(const Session* tagged, const TimeAxisMapping& mapping, bool metrics, const QRectF& bounds) const;
    void updateTags(const ChartTextAtlas& atlas, const TagKey& key);
    int chooseRowGroup(double basePx, double pxPerMs, int64_t topAbs, const Style& style);
    void applyUploads(std::vector<PendingUpload>& uploads, int maxSessions);
    void clearSessions();
    void dropSessionNodes(Session& session);
    void ensureRoot(QSGNode* parentNode);
    void ensureSessionNodes(Session& session);
    void rebuildSession(Session& session, const LayoutKey& key, const Style& style,
                        const ChartTextAtlas& atlas, double basePx, double periodPx,
                        int64_t topAbs, float textFontPx);
    void appendGlyph(std::vector<ChartGlyphInstance>& out, const ChartTextAtlas& atlas,
                     char letter, float cx, float cy, float scale) const;
    // A period letter at a baseline already on a device pixel; its pen snapped to one too.
    void appendLetter(std::vector<ChartGlyphInstance>& out, const ChartTextAtlas& atlas,
                      char letter, double cx, double baseline, double scale, double dpr) const;

    // GUI -> render handoff.
    mutable std::mutex m_pendingMutex;
    std::vector<PendingUpload> m_pendingUploads;
    Style m_pendingStyle;

    // Render-thread state.
    std::vector<PendingUpload> m_drain;
    Style m_style;
    TradeOverlayGrid m_grid;
    int m_gridRows = 0;
    std::map<int64_t, Session> m_sessions;
    TpoRootNode* m_root = nullptr;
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
    GroupKey m_groupKey;
    int m_group = 1;
    chart::ChartTextRule m_textRule;
    chart::ChartTextFit m_textFit;
    bool m_sceneMode = false;
    int64_t m_sceneTop = 0;
    std::vector<double> m_rowBuy, m_rowSell;  // histogram scratch, reused
};
