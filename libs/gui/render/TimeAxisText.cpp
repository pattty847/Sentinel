#include "TimeAxisText.hpp"
#include "AxisLabelFit.hpp"
#include "ChartTextLayout.hpp"
#include "themes/ThemePalette.hpp"

void TimeAxisText::submit(ChartTextRenderer& renderer, const ChartTextAtlas& atlas, const QRectF& bounds,
                          const QRectF& covered) {
    if (atlas.fontPx() <= 0) return;
    std::lock_guard lock(mutex);
    glyphs.clear();
    if (glyphs.capacity() < 1024) glyphs.reserve(1024);
    const bool snap = !qEnvironmentVariableIsSet("SENTINEL_CHART_TEXT_NO_PIXEL_SNAP");
    // Both are centred on the row, so only their horizontal extents can be apart. The measured
    // text includes the glyphs' padding: a few clear pixels beside the ink.
    const auto hidden = [&covered](const QRectF& text) {
        return !covered.isEmpty() && text.right() >= covered.left() && text.left() <= covered.right();
    };
    for (const auto& tick : ticks) {
        ChartTextRun run;
        run.text = tick.label;
        run.anchor = {bounds.left() + tick.position, bounds.center().y()};
        run.color = theme::text2();
        run.scale = scale;
        run.hAlign = ChartTextRun::HorizontalAlign::Center;
        run.vAlign = ChartTextRun::VerticalAlign::Center;
        run.useStableMetrics = true;
        run.pixelSnap = snap;
        QRectF rect;
        if (ChartTextLayout::measureRunRect(atlas, run, rect) &&
            AxisLabelFit::inside(rect.left(), rect.right(), bounds.left(), bounds.right()) &&
            !hidden(rect))
            ChartTextLayout::appendRun(atlas, run, glyphs);
    }
    renderer.submitGlyphs(glyphs, ChartTextRenderer::Priority::High);
}
