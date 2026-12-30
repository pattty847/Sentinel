// Heatmap and candles share the chart's one view timeframe. Still map every layer
// by timestamp through this per-frame mapping; never assume one heatmap bucket per candle bar.
/*
Sentinel — TimeAxisMapping
Role: Single source of truth for world-time/price → screen mapping.
      All chart layers (heatmap, candles, labels, future TPO/footprint)
      consume the same timestamp mapping, regardless of their bucket widths.
Threading: Published before item synchronization on the render thread; consumed by
           all renderers in the same frame.
*/
#pragma once

#include <QRectF>
#include <cmath>
#include <cstdint>
#include "../chart/core/WeekdayAxis.hpp"

// Keep world time/price, grid columns/rows and screen pixels explicit at every
// layer boundary; convert through this mapping rather than mixing coordinates.
struct TimeAxisMapping {
    // View bounds: the drawn window (the raster camera's; a drag is baked in as
    // whole device pixels), in epoch ms on every axis.
    double viewStartMs = 0.0;
    double viewEndMs = 0.0;
    double viewMinPrice = 0.0;
    double viewMaxPrice = 0.0;

    // Data window (ring buffer logical range). dataStartMs and dataEndMs are the grid's origin and
    // end in the axis' own ms (weekdays below); the actual bounds are epoch ms.
    double dataStartMs = 0.0;
    double dataEndMs = 0.0;
    double actualDataStartMs = 0.0;
    double actualDataEndMs = 0.0;
    double dataMinPrice = 0.0;
    double dataMaxPrice = 0.0;

    // Grid params
    double appendMs = 0.0;    // timeframe per bucket (ms)
    double tickSize = 0.0;
    int gridWidth = 0;
    int gridHeight = 0;
    int filledColumns = 0;

    // Screen geometry (computed from overlap)
    QRectF drawRect;          // screen sub-rect where data is visible
    QRectF srcRect;           // texture column/row sub-rect
    double cellW = 0.0;       // pixels per column
    double cellH = 0.0;       // pixels per row

    // Whole-pixel chart mapping (render/ChartRaster.hpp): the surface's device pixel
    // ratio and the drawn device pixels per row and per column (0: not a raster
    // mapping). Row and column edges of the mapping sit on device pixel edges, so a
    // layer that snaps its own geometry rounds y * dpr and x * dpr to integers.
    double dpr = 1.0;
    int rowPxDev = 0;
    int colPxDev = 0;

    // timeOffset is shader-only for ring-texture overlays. Candles, labels and
    // other screen mappings must not apply it; any new use needs an explicit reason.
    float timeOffset = 0.0f;

    bool valid = false;
    // gpu renderer: the columns are the view's epoch buckets (no ring): every bucket
    // that overlaps [viewStartMs, viewEndMs) is data, including the one cut by the left edge.
    bool viewportColumns = false;
    // A daily stock chart that skips weekends: x counts New York weekdays (WeekdayAxis). Times in and
    // out of the helpers below stay epoch ms. Null: elapsed time.
    const chart::WeekdayAxis* weekdays = nullptr;

    // --- World → Screen helpers ---

    // Maps a world-time timestamp to screen X via srcRect → drawRect interpolation.
    // Does NOT incorporate timeOffset (that's shader-only).
    double timeToScreenX(double timeMs) const {
        if (!valid || srcRect.width() <= 0.0 || appendMs <= 0.0)
            return 0.0;
        const double colF = (chart::axisTime(weekdays, timeMs) - dataStartMs) / appendMs;
        const double srcFrac = (colF - srcRect.x()) / srcRect.width();
        return drawRect.x() + srcFrac * drawRect.width();
    }

    // Maps a price to screen Y via srcRect → drawRect interpolation.
    double priceToScreenY(double price) const {
        if (!valid || srcRect.height() <= 0.0 || tickSize <= 0.0)
            return 0.0;
        const double rowF = (dataMaxPrice - price) / tickSize;
        const double srcFrac = (rowF - srcRect.y()) / srcRect.height();
        return drawRect.y() + srcFrac * drawRect.height();
    }

    // Inverse: screen X → world time
    double screenXToTime(double x) const {
        if (!valid || drawRect.width() <= 0.0 || srcRect.width() <= 0.0 || appendMs <= 0.0)
            return 0.0;
        const double srcFrac = (x - drawRect.x()) / drawRect.width();
        const double colF = srcRect.x() + srcFrac * srcRect.width();
        const double at = dataStartMs + colF * appendMs;
        return weekdays ? weekdays->fromAxis(at) : at;
    }

    // Inverse: screen Y → price
    double screenYToPrice(double y) const {
        if (!valid || drawRect.height() <= 0.0 || srcRect.height() <= 0.0 || tickSize <= 0.0)
            return 0.0;
        const double srcFrac = (y - drawRect.y()) / drawRect.height();
        const double rowF = srcRect.y() + srcFrac * srcRect.height();
        return dataMaxPrice - rowF * tickSize;
    }

    // --- Bucket helpers ---

    // Fractional column in data space for a given timestamp.
    double timeToColumnF(double timeMs) const {
        if (appendMs <= 0.0) return 0.0;
        return (chart::axisTime(weekdays, timeMs) - dataStartMs) / appendMs;
    }

    // Epoch-aligned bucket start for a given timestamp.
    int64_t bucketStartMsForTime(double timeMs) const {
        if (appendMs <= 0.0) return 0;
        const int64_t t = static_cast<int64_t>(timeMs);
        const int64_t tf = static_cast<int64_t>(appendMs);
        return (t / tf) * tf;
    }

    // Column index in ring (0..gridWidth-1) for a given timestamp.
    int bucketIndexForTime(double timeMs) const {
        if (appendMs <= 0.0 || gridWidth <= 0) return 0;
        const double col = timeToColumnF(timeMs);
        int idx = static_cast<int>(std::floor(col)) % gridWidth;
        if (idx < 0) idx += gridWidth;
        return idx;
    }

    // Pixels per column.
    double bucketWidthPx() const { return cellW; }

    // --- Visible range ---

    double visibleDataStartMs() const {
        return std::max(viewStartMs, actualDataStartMs);
    }

    double visibleDataEndMs() const {
        return std::min(viewEndMs, actualDataEndMs);
    }
};
