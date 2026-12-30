#pragma once
// One crosshair readout on an axis: a filled pill with its text, in a retained subtree
// (the pill's vertex-colour quad, then its own text renderer above it). Render thread.
// The text is composed into a QString and a glyph list whose capacity is reserved at
// construction, so a moving readout allocates nothing; the pill writes six vertices.
#include "render/ChartTextRenderer.hpp"
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <string_view>
#include <vector>

class QQuickWindow;
class QSGGeometryNode;

namespace chart {
class CrosshairBadge {
public:
    static constexpr double kPadX = 5, kPadY = 2; // logical px around the text
    CrosshairBadge();
    // A vertex-colour triangle mesh of `vertices` zeroed (degenerate) vertices.
    static QSGGeometryNode* colouredMesh(int vertices);
    // The subtree to insert once; a rebuilt scene graph forgets it (onRootRebuilt).
    QSGNode* createRoot();
    void onRootRebuilt();
    // Takes `text` and returns its pill's size at `scale` (logical px); empty when the
    // atlas cannot lay it out.
    QSizeF measure(const ChartTextAtlas& atlas, std::string_view text, float scale);
    // Draws the measured text in `pill` (logical px, snapped to device pixels here).
    void show(QQuickWindow* window, const ChartTextAtlas& atlas, QRectF pill, double dpr);
    void setAccent(unsigned rgb) { accent_=rgb; }
    void hide(QQuickWindow* window, const ChartTextAtlas& atlas);
    bool shown() const { return shown_; }
    QRectF pill() const { return pill_; }        // what is on screen; null while hidden
    const QString& text() const { return text_; } // the last measured text (tests)
    size_t capacityBytes() const { return size_t(text_.capacity()) * sizeof(QChar) + glyphs_.capacity() * sizeof(ChartGlyphInstance); }
private:
    ChartTextRun run() const;
    QSGNode* root_ = nullptr;
    QSGGeometryNode* back_ = nullptr;
    ChartTextRenderer textRenderer_;
    QString text_;
    float scale_ = 1;
    std::vector<ChartGlyphInstance> glyphs_;
    QRectF pill_;
    bool shown_ = false;
    unsigned accent_ = 0;
};
} // namespace chart
