#pragma once
// What lies under a still pointer changes with the camera, the candles and the selection. The
// candle legend and the crosshair's vertical guide both read it again on the same events, so
// they always describe the same candle. GUI thread.
#include "chart/core/ChartViewController.hpp"
#include "chart/core/Crosshair.hpp"
#include <vector>

namespace chart {

// Runs `again` after each change that can put another candle under a still pointer. A frame that
// drew another surface (its size or pixel ratio) reports through the shell instead.
template <class Again>
void onCandleHoverChange(ChartViewController& view, QObject* context, Again again) {
    QObject::connect(&view, &ChartViewController::candlesChanged, context,
                     [&view, again](const QString& symbol, int64_t timeframeMs) {
        if (symbol == view.session().symbol && timeframeMs == view.session().timeframeMs) again();
    });
    QObject::connect(&view, &ChartViewController::timeframeChanged, context, [again] { again(); });
    QObject::connect(&view, &ChartViewController::symbolChanged, context, [again] { again(); });
    const auto* state = view.viewPtr();
    QObject::connect(state, &GridViewState::viewportChanged, context, [again] { again(); });
    QObject::connect(state, &GridViewState::panVisualOffsetChanged, context, [again] { again(); });
    // Follow live can re-anchor the drawn columns without a new window.
    QObject::connect(state, &GridViewState::rasterAnchorXChanged, context, [again] { again(); });
    QObject::connect(&view.zoomGlide(), &ZoomGlide::rasterChanged, context, [again] { again(); });
}

// The candle under `pointer` on the camera the next frame draws (candle_readout::guideBar).
// `scratch` keeps its capacity between calls.
crosshair::Bar hoveredBar(ChartViewController& view, const crosshair::Pointer& pointer, std::vector<CandleBar>& scratch);

} // namespace chart
