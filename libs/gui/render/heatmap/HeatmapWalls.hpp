/*
Sentinel — HeatmapWalls
Role: the GET /api/v1/heatmap/walls query and answer, scanned by HeatmapCellQuery
      over the GPU heatmap's resident picture (HeatmapGpuLayer::scanWalls).
*/
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace heatmap {

struct WallQuery {
    std::optional<int64_t> startMs, endMs;
    std::optional<double> priceMin, priceMax;
    double minQty = 0.0;
    int limit = 20;
    std::optional<double> tick; // unset uses the drawn tick
};

// One price cell and side over the scanned time range: a wall is a level, not a
// minute. qty is its peak aggregated resting size; bucketStartMs is when it peaked.
// minQty only selects walls: meanQty never depends on it. A cell counts for its
// dominant side only, so a column where the other side dominates counts as zero.
// "Known" columns are the recorded columns where this row's cell is valid; unrecorded
// columns, unknown (veil) rows and cells still loading never enter a denominator.
struct Wall {
    int64_t bucketStartMs = 0;
    double priceLow = 0, priceHigh = 0;
    bool ask = false;
    double qty = 0, notional = 0;
    bool forming = false;
    double meanQty = 0;            // mean size over known columns (absent or below minQty counts as is)
    int64_t firstSeenMs = 0, lastSeenMs = 0;
    int columns = 0;               // known columns with a positive dominant-side size >= minQty
    double qualifyingMeanQty = 0;  // mean size over those `columns`
    double qualifyingFraction = 0; // columns / known columns
};

// The book resting now, as the chart draws it in the now column and its extension: one
// observation, never an average. It is kept apart from `walls` (time-weighted averages of
// closed columns) and never enters their peaks, means or column counts.
struct RestingLevel {
    double priceLow = 0, priceHigh = 0;
    bool ask = false;
    double qty = 0, notional = 0; // exact summed size of the dominant side; notional at the cell midpoint
};
enum class RestingState {
    Known,
    NoBook,         // none received, or withdrawn (disconnect, subscribe), or not binnable at this tick
    AwaitingCandle, // nothing dated yet confirms which candle the book belongs to
    NoLiveColumn,   // the chart holds no live column to put it in
    UnknownPrices,  // no selected cell lies wholly inside the received prices
};
struct RestingBook {
    RestingState state = RestingState::NoBook;
    int64_t bucketStartMs = 0;           // the candle the book is drawn in (0 unless Known)
    int64_t extendedToMs = 0;            // Extend repeats that column to here (0: it does not)
    double knownLow = 0, knownHigh = 0;  // wholly known cells; one inside without a level is empty
    bool unknownRows = true;             // some selected cell is unknown
    uint64_t serial = 0;                 // NowBook::serial, as HeatmapTileStats::nowSerial
    std::vector<RestingLevel> levels;    // Known only, by descending qty; at least minQty, at most limit
    bool truncated = false;              // limit left out levels of at least minQty
};

enum class WallError { None, BadTick, InvalidRange, ScanLimit };

struct WallsSnapshot {
    int status = 200;
    int64_t loadedStartMs = 0, loadedEndMs = 0;
    double bandTick = 0;
    int recordedColumns = 0, missingColumns = 0;
    bool noHistory = false; // a timeframe below 1m: nothing is recorded that fine, every closed column is missing
    int64_t recordedEndMs = 0; // end of the newest recorded column scanned (0: none)
    bool unknownRows = false;
    std::vector<Wall> walls;
    bool wallsTruncated = false; // limit left out walls that met minQty (resting has its own flag)
    int64_t rangeStartMs = 0, rangeEndMs = 0;
    double rangePriceMin = 0, rangePriceMax = 0;
    WallError error = WallError::None;
    // With a live book: the bucket the live average was still forming (0: none drawn). It and
    // everything after it are cut from `walls`, as from the picture.
    int64_t formingMs = 0;
    std::optional<RestingBook> resting; // set when the time range selects the now column or its extension
};

} // namespace heatmap
