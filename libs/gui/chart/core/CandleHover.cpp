#include "chart/core/CandleHover.hpp"
#include "chart/core/CandleReadout.hpp"

namespace chart {

crosshair::Bar hoveredBar(ChartViewController& view, const crosshair::Pointer& pointer, std::vector<CandleBar>& scratch) {
    const auto cam = view.camera().rasterCameraNow();
    const auto guides = crosshair::place(cam, pointer, cam.widthDev, cam.heightDev);
    if (!guides.shown) return {};
    const auto& session = view.session();
    return candle_readout::guideBar(view.priceFitter().candleSource(), session.symbol, session.timeframeMs,
                                    guides.timeMs, scratch);
}

} // namespace chart
