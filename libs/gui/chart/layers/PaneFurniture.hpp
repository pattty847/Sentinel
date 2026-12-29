#pragma once
// What every indicator pane draws around its curve: tick rows, the newest value's badge, the mark
// on the cursor's sample, and the text of the title row and the gutter. It knows no indicator:
// a pane hands over one Scene per redraw. Render thread; retained, no allocation per redraw.
#include "chart/core/Crosshair.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "chart/layers/CvdLayerLayout.hpp"
#include "render/ChartTextPrimitives.hpp"
#include <QColor>
#include <QRectF>
#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
class ChartTextAtlas;
class ChartTextRenderer;
class QSGGeometryNode;
class QSGNode;
namespace chart {
using PaneStripStyle = CvdStripStyle;
using PaneStripLayout = CvdStripLayout;

// "14:32 -81.7 BTC", "14:32 no data", "last in view 54.2".
class PaneReadout {
public:
    void clear() { text_[0] = '\0'; value_ = 0; }
    // The bar under the cursor. An empty value prints `none`: no neighbour stands in for it.
    void at(const crosshair::TimeReadout& cursor, int64_t timeframeMs, const char* value, const char* unit,
            const char* none = "no data");
    void rest(const char* what, const char* value, const char* unit);
    std::string_view text() const { return {text_.data()}; }
    const char* c_str() const { return text_.data(); }
    const char* value() const { return text_.data() + value_; }
private:
    std::array<char, 96> text_{};
    size_t value_ = 0;
};

class PaneFurniture {
public:
    struct Mark { double timeMs = 0, value = 0; };
    struct Scene {
        QRectF strip, gutter;
        PaneStripStyle style;
        PaneValueMap map;
        PaneTicks ticks;
        std::optional<double> last;     // the newest value in view: the badge
        std::optional<Mark> sample;     // under the cursor
        std::span<const double> levels; // one baseline or a highlighted interval (static storage)
        bool drawing = false;
        bool oscillator() const { return levels.size() == 2; }
    };
    PaneFurniture() { glyphs_.reserve(kGlyphs); }
    void onRootRebuilt();
    void install(QSGNode& root, QSGGeometryNode& curve);
    void place(const Scene&, const chart_raster::RasterCamera&);

    // Text: begin, title, axis labels, then submit.
    void beginLabels(ChartTextRenderer&);
    struct Title {
        const char* name = "";
        const char* detail = "";
        const char* compact = "";
        const char* readout = "";
        bool cursor = false, held = false;
    };
    void addTitle(const Title&, const ChartTextAtlas&);
    void addAxisLabels(const ChartTextAtlas&);
    void volumeLabels(const QRectF& strip, const QRectF& gutter, const PaneValueMap& map,
                      ChartTextRenderer& text, const ChartTextAtlas& atlas);
    void submit(ChartTextRenderer&);

    std::span<const ChartGlyphInstance> glyphs() const { return glyphs_; }
    const QRectF& badge() const { return badge_; }
    void clearLabels() { glyphs_.clear(); }
private:
    static constexpr size_t kGlyphs = 256;
    // Returns the text's right edge, or the box's left when it does not fit.
    double addLabel(const char*, const QRectF&, const ChartTextAtlas&, const QColor&, bool center = false);
    QColor readingColor(bool cursor) const;
    void drawGrid(double dpr);
    void drawMarks(const chart_raster::RasterCamera&);
    Scene scene_;
    QSGGeometryNode *grid_ = nullptr, *node_ = nullptr;
    double gridDpr_ = 0;
    int gridCapacity_ = 0;
    QRectF badge_;
    bool reserved_ = false;
    std::vector<ChartGlyphInstance> glyphs_;
};
} // namespace chart
