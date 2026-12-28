#pragma once
#include "chart/layers/IChartLayer.hpp"
#include "chart/core/Crosshair.hpp"
#include "chart/core/FlowFooterCells.hpp"
#include "chart/feeds/CvdState.hpp"
#include "render/ChartTextPrimitives.hpp"
#include <QSGGeometry>
#include <array>
#include <optional>
#include <string_view>
#include <vector>

class ChartTextRenderer;
class QSGOpacityNode;
class QSGGeometryNode;
namespace chart {
class FlowFooterLayer final : public IChartLayer {
public:
    explicit FlowFooterLayer(std::shared_ptr<CvdState> state);
    std::string_view name() const override { return "flowFooter"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void submitLabels(const ChartFrame&, LayerNodeContext&);
    // The cells form's readout for the chart's shared time cursor, after updateNodes. Nothing in Adaptive.
    void submitReadout(const crosshair::TimeReadout&, const ChartTextAtlas&, ChartTextRenderer&);
    bool drawing() const { return drawing_; }
    QRectF bounds() const { return bounds_; }
    int64_t columnStride() const { return stride_; }
    int columnCount() const { return columns_; }
    const auto& glyphs() const { return glyphs_; }
    // The cells form (tests).
    const auto& spans() const { return spans_; }
    const FooterView& view() const { return view_; }
    const std::optional<FooterCell>& hovered() const { return hovered_; }
    std::string_view readout() const { return readout_.data(); }
    const auto& readoutGlyphs() const { return readoutGlyphs_; }
    double cellLabelWidth() const { return labelWidth_; }
    int builds() const { return builds_; }
    int vertices() const { return vertices_; }
    int capacity() const { return capacity_; }
private:
    struct Key {
        uint64_t revision = 0;
        qint64 atlas = 0;
        QRectF bounds;
        double left = 0, column = 0, timeframe = 0, dpr = 0, start = 0, end = 0;
        bool drawing = false, atlasReady = false;
        CvdReset reset = CvdReset::Day;
        FooterMode mode = FooterMode::Adaptive;
        bool operator==(const Key&) const = default;
    };
    Key key_;
    bool built_ = false;
    static constexpr int kColumns = 1024, kGlyphs = kColumns * 18 + 32;
    using Vertex = QSGGeometry::ColoredPoint2D;
    double measure(const char*, const ChartTextAtlas&) const;
    void text(const char*, const QRectF&, const ChartTextAtlas&, const QColor&, bool right,
              std::vector<ChartGlyphInstance>* into = nullptr);
    void drawColumns(const ChartFrame&, const ChartTextAtlas&, Vertex*&);
    bool cells() const { return captured_.footerMode == FooterMode::ExactCells; }
    FooterData data() const;
    void placeCells(const ChartFrame&, const ChartTextAtlas&);
    void drawCells(const ChartTextAtlas&, Vertex*&);
    void rebuild(const ChartFrame&, const ChartTextAtlas&, bool atlasReady);
    void readCursor(const ChartTextAtlas&);
    void composeReadout(bool brief);
    void idleTitle(bool brief);
    bool usesSecondTotals() const;
    void measureAtlas(const ChartTextAtlas&);
    double gutterWidth(const ChartTextAtlas&);
    void drawGutter(double width, const ChartTextAtlas&);
    qint64 measuredAtlas_ = 0;
    int measuredFontPx_ = 0;
    double labelWidth_ = 0, deltaLabelWidth_ = 0, cumLabelWidth_ = 0, spaceWidth_ = 0;
    char unit_[kFooterUnitGlyphs + 1] = {};
    int64_t stride_ = 1;
    void column(int index, double x, double width, const ChartTextAtlas&, Vertex*&);
    std::shared_ptr<CvdState> state_;
    CvdPresentation captured_;
    QSGOpacityNode* gate_ = nullptr;
    QSGGeometryNode* node_ = nullptr;
    QRectF bounds_;
    FlowFooterLayout layout_;
    bool drawing_ = false, reserved_ = false;
    int columns_ = 0, vertices_ = 0, capacity_ = 0, builds_ = 0;
    crosshair::TimeReadout cursor_;
    FooterView view_;
    FooterDensity density_ = FooterDensity::Text;
    std::vector<FooterSpan> spans_;
    std::optional<FooterCell> hovered_;
    std::array<char, 256> readout_{};
    std::vector<ChartGlyphInstance> readoutGlyphs_;
    bool readoutReserved_ = false;
    std::vector<ChartGlyphInstance> glyphs_;
};
} // namespace chart
