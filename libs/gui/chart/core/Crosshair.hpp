#pragma once
// The chart crosshair, Qt-free: where the pointer's guides land on the drawn camera and
// the price and time they read there. The guides follow the free pointer (no snapping
// to rows, candles or drawings); the values come from the frame's raster camera, so a
// camera that moves under a still pointer changes the readout, not the guides.
// Text is composed into a caller's char buffer: nothing allocates per frame.
#include "PriceDisplayUnit.hpp"
#include "render/ChartRaster.hpp"
#include <cstdint>

namespace chart::crosshair {

// The pointer over the price plot, logical px in the chart item's coordinates.
struct Pointer {
    bool inside = false;
    double x = 0, y = 0;
    bool operator==(const Pointer&) const = default;
};

// What the GUI thread hands the render thread to format values: the symbol's display
// unit and the chart time zone's UTC offset at the pointer's time (the GUI thread reads
// both; the render thread only applies them).
struct Format {
    sentinel::PriceDisplayUnit unit;
    int offsetSeconds = 0;
    bool operator==(const Format&) const = default;
};

// The guides of one frame, item-relative device px. Each guide is one device pixel
// wide: the column xDev and the row yDev the pointer is on.
struct Guides {
    bool shown = false;
    int xDev = 0, yDev = 0;
    double price = 0;  // read at the pointer, not at the snapped row
    double timeMs = 0; // epoch ms at the pointer
    bool operator==(const Guides&) const = default;
};

// The time readout the price plot hands the time-axis pane (written in the chart's
// sync, read by the pane after every item synced; both on the render thread).
struct TimeReadout {
    bool shown = false;
    double x = 0;      // the vertical guide's centre, logical px from the plot's left
    double timeMs = 0; // Guides::timeMs
    int64_t timeframeMs = 0;
    int offsetSeconds = 0;
    bool operator==(const TimeReadout&) const = default;
};

// The guides over a plot of widthDev x heightDev device px. Hidden when the pointer is
// outside the plot or the camera cannot map it.
Guides place(const chart_raster::RasterCamera& camera, Pointer pointer, int widthDev, int heightDev);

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
// (14:32:59.97 at seconds reads 14:32:59). Returns the length.
int formatTime(double timeMs, int64_t timeframeMs, int offsetSeconds, char (&out)[kTextCap]);

// The start of a badge `size` long, centred on `centre` and kept within [lo, hi]
// (a badge longer than the range starts at lo).
double clampedStart(double centre, double size, double lo, double hi);

} // namespace chart::crosshair
