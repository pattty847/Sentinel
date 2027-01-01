#pragma once
// The chart crosshair, Qt-free: where the pointer's guides land on the drawn camera and
// the price and time they read there. The horizontal guide and the price follow the free
// pointer, except while a drawing or a measurement takes a candle's price: they are then
// that one's (Pointer::price). The vertical guide is free too, except over a single drawn
// candle: there it stands on that candle's wick and reads its start (onBar). The values come
// from the frame's raster camera, so a camera that moves under a still pointer changes the
// readout.
// Text is composed into a caller's char buffer: nothing allocates per frame.
#include "PriceDisplayUnit.hpp"
#include "render/ChartRaster.hpp"
#include <vector>
#include <cstdint>
#include <optional>

namespace chart::crosshair {

// The pointer over the price plot, logical px in the chart item's coordinates. Over another
// pane it is a time cursor only: x is shared, and y names no price.
struct Pointer {
    bool inside = false;
    double x = 0, y = 0;
    bool timeOnly = false;
    std::optional<double> price{}; // the exact price the row stands on instead of y
    bool operator==(const Pointer&) const = default;
};

// The chart time zone's UTC offsets over [coverFromMs, coverToMs): segment i starts at
// fromMs[i] (the first at coverFromMs). The GUI thread builds it from the zone's
// transitions around the displayed window; the render thread looks up the drawn
// timestamp, so a camera that crosses a daylight-saving change under a still pointer
// reads the right wall clock. Every transition in the cover is kept (no cap): the table is
// rebuilt in place only when the window leaves the cover or the zone changes, and keeps its
// capacity. Outside the cover the nearest segment's offset applies.
struct ZoneTable {
    int64_t coverFromMs = 0, coverToMs = 0;
    std::vector<int64_t> fromMs;
    std::vector<int> offsetSeconds;
    uint64_t builds = 0; // resets (tests: no rebuild while the cover holds)
    void reset(int64_t coverFrom, int64_t coverTo);
    void add(int64_t from, int offset);
    int offsetAt(double timeMs) const;
    bool covers(int64_t from, int64_t to) const { return !fromMs.empty() && from >= coverFromMs && to <= coverToMs; }
};

// What the GUI thread hands the render thread to format the price: the symbol's display unit,
// and whether it is an equity (EQ:). An equity has no heatmap to supply a price tick, so its
// camera's tick is one pixel of the span: a position's resolution, never a price's precision.
struct Format {
    sentinel::PriceDisplayUnit unit;
    bool equity = false;
    bool operator==(const Format&) const = default;
};

// The candle under the pointer, as the GUI thread found it: its own [startMs, endMs) at the
// chart's interval. Empty where there is no single traded candle, and then it holds no time.
struct Bar {
    int64_t startMs = 0, endMs = 0, timeframeMs = 0;
    bool holds(double timeMs, double tfMs) const {
        return timeframeMs > 0 && double(timeframeMs) == tfMs && timeMs >= double(startMs) && timeMs < double(endMs);
    }
    // The earliest time a readout can show in a window from `windowStart`.
    int64_t coverFrom(int64_t windowStart) const { return timeframeMs > 0 && startMs < windowStart ? startMs : windowStart; }
    bool operator==(const Bar&) const = default;
};

// The guides of one frame, item-relative device px. Each guide is one device pixel
// wide: the column xDev and the row yDev.
struct Guides {
    bool shown = false;
    int xDev = 0, yDev = 0;
    double price = 0;  // Pointer::price, else read at the pointer, not at the snapped row
    double timeMs = 0; // epoch ms at the pointer, or the start of the candle xDev stands on
    bool timeOnly = false; // no row and no price
    bool onBar = false;    // xDev and timeMs are a candle's, not the pointer's
    bool operator==(const Guides&) const = default;
};

// The time cursor the price plot hands every pane below it (written in the chart's
// sync, read by the panes after every item synced; both on the render thread).
struct TimeReadout {
    bool shown = false;
    double x = 0;      // the vertical guide's centre, logical px from the plot's left
    double timeMs = 0; // Guides::timeMs
    int64_t timeframeMs = 0;
    int offsetSeconds = 0;
    int xDev = 0; // the vertical guide's device column: every pane draws this one
    bool onBar = false; // timeMs is a candle's start
    // What holds timeMs has not begun on the frame's clock, so nothing can be there: the flow and
    // CVD bucket (at least one second), and the chart's own candle, which RSI reads.
    bool ahead = false, candleAhead = false;
    // The step a badge writes timeMs with. A candle of a day or more that starts inside the
    // zone's day shows the clock too: its date alone would name the day before.
    int64_t precisionMs() const;
    bool operator==(const TimeReadout&) const = default;
};

// The guides over a plot of widthDev x heightDev device px. Hidden when the pointer is
// outside the plot or the camera cannot map it.
Guides place(const chart_raster::RasterCamera& camera, Pointer pointer, int widthDev, int heightDev);
// `guides` with the vertical one on `bar`'s wick, drawn at device column `wickDev`, and reading
// the bar's start. The row and the price stay. Unchanged when the guides are hidden or the
// wick is outside the plot's `widthDev` columns.
Guides onBar(Guides guides, const Bar& bar, int wickDev, int widthDev);

// Dash and gap lengths in whole device px for `dpr` (4 and 3 logical px, at least 1).
struct Dashes {
    int dashDev = 4, gapDev = 3;
    int stepDev() const { return dashDev + gapDev; }
    // Dashes along `lengthDev` device px (the last may be cut by the end).
    int count(int lengthDev) const { return lengthDev > 0 ? (lengthDev + stepDev() - 1) / stepDev() : 0; }
};
Dashes dashes(double dpr);

constexpr int kTextCap = 40; // longest badge text plus room

// `price` in `unit` with the decimals of `tick` (the drawn row) in that unit, grouped in
// thousands like the price axis ("87,123.5"); non-finite: "-". Returns the length.
int formatPrice(double price, double tick, sentinel::PriceDisplayUnit unit, char (&out)[kTextCap]);

// `timeMs` (epoch ms) as the wall clock `offsetSeconds` from UTC, at the precision the timeframe
// resolves: the date from one day up ("2026-12-18"), minutes below a day
// ("2026-12-18 14:32"), seconds below a minute, and tenths, hundredths or thousandths
// of a second below one second as the timeframe needs. Truncated, never rounded up
// (14:32:59.97 at seconds reads 14:32:59). `brief` drops the date below a day (time
// first: "14:32:05.9") and the year from a day up ("12-18"), for a narrow axis.
// Returns the length.
int formatTime(double timeMs, int64_t timeframeMs, int offsetSeconds, char (&out)[kTextCap], bool brief = false);

// The start of a badge `size` long, centred on `centre` and kept within [lo, hi]
// (a badge longer than the range starts at lo).
double clampedStart(double centre, double size, double lo, double hi);

} // namespace chart::crosshair
