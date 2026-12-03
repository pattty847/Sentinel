#pragma once
#include "chart/layers/IChartLayer.hpp"
#include "chart/core/PriceLine.hpp"
#include <cstdint>

class QSGOpacityNode;
class QSGGeometryNode;

namespace chart {
struct CvdPresentation;
// A dotted horizontal line at the newest trade price (ChartFrame::linePrice) across the
// price plot: round dots (the trade bubble shader, one quad each) in one mesh under a
// gate. The mesh is rebuilt only when the pattern changes (plot width, device pixel
// ratio); a price or camera move rewrites only the vertices' y. No price, the price
// outside the plot, or the line turned off: the gate closes and nothing else changes.
// Foreground plane, before the ladder and the text: above the heatmap, footprint,
// candles and bubbles, below every label.
class PriceLineLayer final : public IChartLayer {
public:
    explicit PriceLineLayer(const CvdPresentation* cvd = nullptr,
                            price_line::Style style = price_line::styleFromEnvironment());
    ~PriceLineLayer() override;
    std::string_view name() const override { return "priceLine"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    // GUI thread (the setting); applied at the next sync.
    void setEnabled(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }
    // GUI thread, on a trade of the chart's symbol: true when a frame would move, show or
    // hide the line (on, a price the last frame did not draw, and the line drawn or the
    // price inside the last frame's drawable prices, the price plot above any CVD strip). Repeats of one price ask once.
    bool needsFrame(double price);
    // Observers (tests).
    const price_line::Style& style() const { return style_; }
    const price_line::Dots& drawn() const { return drawn_; } // count 0: hidden
    bool shown() const { return drawn_.count > 0; }
    uint64_t meshBuilds() const { return meshBuilds_; }
    uint64_t dirtyMarks() const { return dirtyMarks_; }
    const QSGGeometryNode* mesh() const { return mesh_; }
    double rowYDev() const { return rowDev_; } // the mesh's row centre
private:
    void build(const price_line::Dots& dots, double dpr);
    void placeRow(double centreYDev, double dpr);
    void show(const price_line::Dots& dots, double dpr);
    void hide();
    const CvdPresentation* cvd_ = nullptr;
    price_line::Style style_;
    // GUI-thread values, read and written only while the GUI thread is blocked in sync.
    bool enabled_ = true;
    double requested_ = 0;              // the price a frame was last asked for
    double viewMin_ = 0, viewMax_ = 0;  // the last frame's drawable prices (viewMin_, viewMax_]
    // Render-thread scene state.
    bool drawEnabled_ = true;
    bool wanted_ = false; // a container is needed (once on with a price; kept after)
    QSGOpacityNode* gate_ = nullptr;
    QSGGeometryNode* mesh_ = nullptr;
    price_line::Dots pattern_;   // the mesh's pattern (centreYDev unused)
    double patternDpr_ = 0, rowDev_ = 0;
    float half_ = 0; // a dot quad's half size, logical px
    price_line::Dots drawn_;     // what is on screen (count 0: hidden)
    int capacity_ = 0;
    uint64_t meshBuilds_ = 0, dirtyMarks_ = 0;
};
} // namespace chart
