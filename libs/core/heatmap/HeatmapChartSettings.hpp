#pragma once
// Persistable chart values, no Qt/GUI types. Tick values are integer price units
// (price * source priceScale), the same units as ManualTickMemory.
#include "HeatmapResolution.hpp"
#include <string>
#include <vector>

namespace heatmap {
struct GradientStop {
    double position = 0;
    std::string color = "#000000"; // #RRGGBB or #RRGGBBAA
    bool operator==(const GradientStop &) const = default;
};
struct HeatmapChartSettings {
    // Payload for explicit UI/API tick choices only; never a chart default or
    // chart/layout setting. The layer owns the resolved tick and symbol/tf memory.
    int64_t manualTick = 100;
    int crossfadeMs = 150;
    bool showBandEdges = false;
    std::string palettePreset = "Tide";
    std::vector<GradientStop> bidGradient{{0, "#00000000"}, {1, "#5ad5ef"}};
    std::vector<GradientStop> askGradient{{0, "#00000000"}, {1, "#ffae78"}};
    double sensitivityMin = 0.05, sensitivityMax = 50, opacity = 1; // active symbol, base units
    std::string sensitivitySymbol; // active symbol; empty for direct layer callers
    bool sensitivityReady = true;  // false until an unsaved symbol has a price
    bool smoothZoomOut = false;
    uint64_t gpuCapBytes = 320ull << 20, uploadBudgetBytes = 8ull << 20;
    int prefetchTiles = 1, liveMinIntervalMs = 500;
    bool showTelemetry = false;
    bool showTrades = false;
    bool tradesAboveCandles = true;
    bool showPriceLine = true; // dotted line at the last trade price across the price plot
    bool crosshair = true;     // pointer mode: crosshair guides and axis readouts; false the arrow
    double tradeMinNotional = 0; // 0 all, -1 visible median, >0 fixed quote minimum
    std::string bubblePlacement = "individual";
    std::string bubblesOverFootprint = "over";
    std::string paperPositionStyle = "tag";
    bool skipStockWeekends = true; // 1D stock charts leave Saturday and Sunday out of the time axis
    // Announced premarket, after-hours and overnight time behind 15m and 4h stock charts.
    bool showStockSessions = true;
    std::string stockPremarketColor = "#FF9800", stockAfterHoursColor = "#2664FF", stockOvernightColor = "#D500FF";
    double stockPremarketOpacity = 0.08, stockAfterHoursOpacity = 0.08, stockOvernightOpacity = 0.08; // 0 hides that one
    std::string timeZoneId = "local"; // system local, UTC, or an IANA zone id (DisplayTime)
    // Liquidity labels (S7b, owner decision 1/2): on every coloured cell, all or none per
    // frame by the chart text rule below; USD (price x size) or the asset amount
    // ("usd" or "asset").
    bool showLabels = true;
    std::string labelCurrency = "usd";
    bool labelCurrencySymbol = false; // USD cell labels omit '$' by default
    // The chart text rule (chart::ChartTextRule) for heatmap labels, footprint numbers and
    // TPO letters: text grows with its cell from textMinPx to textMaxPx (logical px) and
    // needs textPadPx on each side, or the layer draws none.
    int textMinPx = 13, textMaxPx = 18, textPadPx = 2;
    std::string candleUpColor = "#2EBD85", candleDownColor = "#F6465D";
    std::string candleWickColor = "auto"; // auto follows each candle's body color
    double candleBodyOpacity = 1;
    int candleWickWidth = 1; // device pixels
    double candleBodyFraction = 0.85;
    int candleMaxBodyPx = 71; // logical pixels
    std::string volumeUpColor = "auto", volumeDownColor = "auto";
    bool volumeConnected = true;
    bool volumeCustomWidth = false;
    double volumeBodyFraction = 0.85;
    int volumeMaxBodyPx = 71;
    bool showVolumeBars = true;
    std::string volumePlacement = "overlay";
    int volumePanePx = 64; // preferred logical height, independent of the overlay band
    double volumeBandPercent = 22;
    double volumeOpacity = 0.45;
    // Indicator heights use logical px, 0..400 (0 disables). The order
    // includes hidden indicators so each can return to the same slot.
    bool flowFooter = false;
    std::string footerMode = "exact";
    std::string paneOrder = "volume,cvd,rsi";
    int cvdStripPx = 0, rsiStripPx = 0;
    std::string cvdReset = "visible", cvdStyle = "line", cvdFillAnchor = "auto";
    // Flow-backed footprint presentation.
    std::string footprintFill = "brightness";
    std::string footprintIntensity = "bar";
    std::string footprintCandle = "spine";
    double footprintDustNotional = 2500;
    bool footprintNumbers = true;
    // The heatmap's newest book column drawn forward from the live edge to the price axis
    // (the header's Heatmap menu, Extend); draws only with the heatmap layer.
    bool extendHeatmap = false;
    // Chart-edge book ladder (chart menu): bars over the price pane's right edge, at most
    // ladderWidthPx logical px long (60..240).
    bool showLadder = false;
    int ladderWidthPx = 64;
    // Wall radar on the ladder (chart menu): bins at or above wallMultiple x the side's
    // median row size are drawn as walls; 1.5..20.
    bool showWallRadar = false;
    double wallMultiple = 4;
    // Market profile (MP, the header's MP menus): the TPO square width ("15m" or "30m";
    // the engine keeps 15-minute periods and folds them) and the calendar session
    // ("day", "week" from Monday, "month") in the chart time zone.
    std::string profileSquares = "15m";
    std::string profileSession = "day";
    // Naked levels carried right from each profile until price revisits them: "off", "poc",
    // or "all" (POC, VAH and VAL).
    std::string profileNaked = "off";
    // The candle style ("candle", "hollow" up candles, "line" through closes): the header's
    // Candles menu; the Candles layer icon shows it.
    std::string candleStyle = "candle";
    bool operator==(const HeatmapChartSettings &) const = default;
};
} // namespace heatmap
