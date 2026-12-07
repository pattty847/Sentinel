#include "TimeAxisText.hpp"
#include "AxisLabelFit.hpp"
#include "ChartTextLayout.hpp"
#include "themes/ThemePalette.hpp"

void TimeAxisText::submit(ChartTextRenderer& renderer, const ChartTextAtlas& atlas, const QRectF& bounds) {
    if (atlas.fontPx() <= 0) return;
    std::lock_guard lock(mutex);
    glyphs.clear();
    if (glyphs.capacity() < 1024) glyphs.reserve(1024);
    const bool snap = !qEnvironmentVariableIsSet("SENTINEL_CHART_TEXT_NO_PIXEL_SNAP");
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
            AxisLabelFit::inside(rect.left(), rect.right(), bounds.left(), bounds.right()))
            ChartTextLayout::appendRun(atlas, run, glyphs);
    }
    renderer.submitGlyphs(glyphs, ChartTextRenderer::Priority::High);
}
