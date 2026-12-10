#pragma once
// Naked levels of the profile layer (render thread): each finished profile's POC (and, for
// Naked::All, VAH/VAL) as a horizontal line from the profile's end to where the engine's
// revisit scan ended it (ProfileLevels.hpp):
//   Touched     solid, dimmed, ends at the touching minute; no tag.
//   Open        solid, full colour, runs to the pane's right edge; tag at its end.
//   Unresolved  dashed, ends at the first minute the loaded data does not cover; faded tag.
// Statistics come from the snapshot, never from zoom; a frame only maps them to pixels and
// rebuilds geometry when the camera, pane, data or look changes. Lines are drawn in both
// looks (blocks and squares). Tags ("nPOC 47,650") sit at the line's right end inside the
// pane, newest profile first; a tag that would overlap a placed one or leave the pane, or is
// wider than its line, is not drawn.
#include "ProfileState.hpp"
#include "datasources/ProfileSnapshot.hpp"
#include "render/ChartRaster.hpp"
#include "render/ChartTextPrimitives.hpp"
#include "render/TpoProfileModel.hpp"
#include <QRectF>
#include <QSGNode>
#include <functional>
#include <string>

class ChartTextAtlas;
class ChartTextNode;
class QQuickWindow;
class QSGGeometryNode;
namespace profile_render {
struct LevelMark {
    int64_t profileEndMs = 0;
    tpo::Level level = tpo::Level::Poc;
    sentinel::profile::LevelEnd end = sentinel::profile::LevelEnd::Open;
    double x0 = 0, x1 = 0, y = 0; // item coordinates; y on a device pixel
    std::string text;             // "nPOC 47,650"
    QRectF tag;                   // empty when no tag is drawn
};
struct LevelFrame {
    const chart_raster::RasterCamera* camera = nullptr;
    QRectF surface, pane;
    double rightInsetPx = 0; // kept free at the pane's right edge (the squares' level tags)
};
// The text of a level price (LevelRun::price2, twice the price in integer units), with
// thousands separators and the tick's decimals (one more for a centre between two ticks):
// BTC row 4765's POC -> "47,655".
std::string levelPrice(int64_t price2, const sentinel::profile::Grid& grid);
// Lines and tag rects for the visible profiles; `tagWidth` measures a tag's text in px.
std::vector<LevelMark> layoutLevels(const ProfileSnapshot&, const Presentation&, const LevelFrame&,
                                    const std::function<double(const std::string&)>& tagWidth);

class ProfileLevelNode final : public QSGNode {
public:
    ProfileLevelNode();
    void update(const ProfileSnapshotPtr&, const Presentation&, const LevelFrame&, QQuickWindow*,
                const ChartTextAtlas&, bool atlasReady);
    const std::vector<LevelMark>& marks() const { return marks_; } // tests: as last drawn
private:
    struct Key {
        const ProfileSnapshot* snapshot = nullptr;
        Naked naked = Naked::Off;
        Measure measure = Measure::Time;
        tpo::StyleModel look;
        std::array<QColor, 3> colors;
        double colPxF = 0, tfMs = 0, leftF = 0, rowPxF = 0, tick = 0, topF = 0, dpr = 0;
        QRectF surface, pane;
        double inset = 0;
        bool text = false;
        qint64 atlasKey = 0;
        bool operator==(const Key&) const = default;
    };
    void rebuild(const Presentation&, const LevelFrame&, const ChartTextAtlas&, bool text);
    QSGGeometryNode* lines_ = nullptr;
    ChartTextNode* light_ = nullptr;
    ChartTextNode* dark_ = nullptr;
    std::vector<ChartGlyphInstance> lightGlyphs_, darkGlyphs_;
    std::vector<LevelMark> marks_;
    ProfileSnapshotPtr snapshot_;
    Key key_;
    bool built_ = false;
};
} // namespace profile_render
