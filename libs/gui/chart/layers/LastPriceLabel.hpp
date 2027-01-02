#pragma once
// The active price and the forming bar's time left are independent. The
// reserved rectangle is consumed by axis ticks and the crosshair during
// the same frame. A long price can extend into the plot.
#include "chart/core/Crosshair.hpp"
#include "chart/layers/IChartLayer.hpp"
#include "render/ChartTextRenderer.hpp"
#include <QRectF>
#include <QString>
#include <vector>

class QSGGeometryNode;
struct PaneRenderSource;

namespace chart {
class LastPriceLabel final : public IChartLayer {
public:
    static constexpr float kCountdownScale = 0.88f; // of the axis label size
    explicit LastPriceLabel(PaneRenderSource& panes);
    std::string_view name() const override { return "lastPriceLabel"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void setShowPrice(bool show) { showPrice_ = show; }
    void setCountdown(const QString& text) { countdown_ = text; }
    void setFormat(crosshair::Format format) { format_ = format; }
    bool enabled() const { return showPrice_ || !countdown_.isEmpty(); }
    bool needsFrame(double price) const { return price != price_; }
    const QRectF& reserved() const { return next_.pill; }
    // Observers (tests).
    const QString& priceText() const { return priceText_; }
    const QString& countdownText() const { return next_.countdown; }
    QRectF countdownRow() const;
    uint64_t writes() const { return writes_; }
    uint64_t formats() const { return formats_; }
private:
    struct Label {
        QRectF pill;
        QString countdown;
        uint64_t priceRevision = 0;
        double priceHeight = 0;
        bool countdownAbove = false;
        float scale = 0, countdownScale = 0;
        bool operator==(const Label&) const = default;
    };
    Label place(const ChartFrame&);
    void formatPrice(double price, const chart_raster::RasterCamera&);
    void line(const ChartTextAtlas&, const QString& text, float scale, double centreY);
    PaneRenderSource& panes_;
    bool showPrice_ = false;
    QString countdown_, priceText_;
    double price_ = 0, tick_ = 0; // tick_ 0: the price's own precision
    crosshair::Format format_, formattedUnit_;
    Label next_, drawn_;
    QSGNode* root_ = nullptr;
    QSGGeometryNode* back_ = nullptr;
    ChartTextRenderer text_;
    std::vector<ChartGlyphInstance> glyphs_;
    uint64_t writes_ = 0, formats_ = 0;
};
} // namespace chart
