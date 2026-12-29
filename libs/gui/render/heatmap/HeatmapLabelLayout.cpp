#include "HeatmapLabelLayout.hpp"
#include "themes/ThemePalette.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace heatmap::gpu {
namespace {
double snap(double v, double dpr) { return std::round(v * dpr) / dpr; }
bool finite(double v) { return std::isfinite(v); }
// Relative luminance of the displayed pixel. Keep transfer functions out of
// the loop over visible labels, including when opacity or the palette changes.
const auto linear = [] {
    std::array<float, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
        const float v = float(i) / 255;
        table[i] = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    }
    return table;
}();
bool darkInk(const std::array<float, 4> &premul) {
    const auto background = theme::chartBackground();
    auto channel = [&](size_t idx, int base) {
        const float c = 255 * premul[idx] + (1.0f - premul[3]) * base;
        return linear[size_t(std::clamp(c + .5f, 0.0f, 255.0f))];
    };
    const float y = 0.2126f * channel(0, background.red()) + 0.7152f * channel(1, background.green()) +
                    0.0722f * channel(2, background.blue());
    return y > 0.179129f; // equal black and white contrast at sqrt(0.05 * 1.05) - 0.05
}
bool sameScale(const chart::ChartTextView &a, const chart::ChartTextView &b) {
    return a.rule == b.rule && a.dpr == b.dpr && std::abs(a.cellWidth - b.cellWidth) < 1e-6 &&
           std::abs(a.cellHeight - b.cellHeight) < 1e-6;
}
} // namespace

HeatmapLabelLayout::HeatmapLabelLayout() {
    // The query's window limit (16,000 cells) bounds every per-cell vector; the
    // grid limits bound the per-frame column/row edges.
    for (auto &runs : runOfCell_) runs.reserve(16'000);
    runs_.reserve(16'000 * chart::kNumberForms);
    glyphs_.reserve(16'000 * 8 * chart::kNumberForms);
    columnX_.reserve(16'385);
    rowY_.reserve(16'385);
    blocked_.reserve(16'000);
}

void HeatmapLabelLayout::reset() {
    built_.reset();
    builtBook_.reset();
    builtAtlas_ = nullptr;
    builtAtlasKey_ = 0;
    fit_ = settled_ = prior_ = {};
    scope_ = {};
}

size_t HeatmapLabelLayout::capacityBytes() const {
    size_t cells = 0;
    for (const auto &runs : runOfCell_) cells += runs.capacity();
    return glyphs_.capacity() * sizeof(UnitGlyph) + runs_.capacity() * sizeof(Run) + cells * sizeof(int32_t) +
           (columnX_.capacity() + rowY_.capacity()) * sizeof(double) + blocked_.capacity();
}

void HeatmapLabelLayout::appendRun(const LabelCell &cell, size_t index, int form,
                                   const ChartTextAtlas &atlas, const LabelStyle &style) {
    if (tiles::cellState(cell.word) != tiles::kCellValid || !(cell.word & 0x7fffu)) return;
    const char *text = style.usd ? cell.usd[form] : cell.asset[form];
    Run run;
    run.first = uint32_t(glyphs_.size());
    run.code = uint16_t(cell.word & 0xffffu);
    float pen = 0, minX = std::numeric_limits<float>::max(), maxX = std::numeric_limits<float>::lowest();
    run.top = std::numeric_limits<float>::max();
    run.bottom = std::numeric_limits<float>::lowest();
    for (const char *c = text; *c; ++c) {
        if (style.usd && !style.currencySymbol && *c == '$') continue;
        const auto code = static_cast<unsigned char>(*c);
        const auto &g = code < chars_.size() ? chars_[code] : atlas.glyph(QChar(*c));
        if (g.advance > 0 && !g.uv.isNull()) {
            minX = std::min(minX, pen + float(g.bounds.left()));
            maxX = std::max(maxX, pen + float(g.bounds.right()));
            run.top = std::min(run.top, float(g.bounds.top()));
            run.bottom = std::max(run.bottom, float(g.bounds.bottom()));
            glyphs_.push_back({pen + float(g.bounds.left()), float(g.bounds.top()), float(g.bounds.width()),
                               float(g.bounds.height()), g.uv});
        }
        pen += g.advance;
    }
    run.count = uint16_t(glyphs_.size() - run.first);
    if (!run.count) return;
    for (uint32_t k = run.first; k < glyphs_.size(); ++k) glyphs_[k].left -= minX;
    run.boxWidth = maxX - minX;
    runOfCell_[size_t(form)][index] = int32_t(runs_.size());
    runs_.push_back(run);
}

void HeatmapLabelLayout::rebuild(const LabelCells &cells, const ChartTextAtlas &atlas, const LabelStyle &style) {
    ++stats_.rebuilds;
    glyphs_.clear();
    runs_.clear();
    if (&atlas != builtAtlas_ || atlas.image().cacheKey() != builtAtlasKey_) {
        for (size_t i = 0; i < chars_.size(); ++i) chars_[i] = atlas.glyph(QChar(char(i)));
    }
    const float pad = float(atlas.paddingPx());
    const auto &zero = atlas.glyph(QChar('0'));
    digitTop_ = float(zero.bounds.top()) + pad;
    digitBottom_ = float(zero.bounds.bottom()) - pad;
    for (int form = 0; form < chart::kNumberForms; ++form) {
        runOfCell_[size_t(form)].assign(cells.cells.size(), -1);
        for (size_t row = 0; row < cells.grid.rows; ++row) {
            const size_t first = row * cells.grid.columns;
            for (size_t x = 0; x < cells.grid.columns; ++x) {
                if (x != bookColumn_) appendRun(cells.cells[first + x], first + x, form, atlas, style);
            }
        }
    }
    historyGlyphs_ = glyphs_.size();
    historyRuns_ = runs_.size();
    builtBook_.reset();
}

// Only the live column occupies the tail. Shrink it before each replacement
// and clear even a withdrawn cell's index, so no old glyph survives a pull.
void HeatmapLabelLayout::refreshBook(const LabelCells &cells, const ChartTextAtlas &atlas, const LabelStyle &style) {
    if (bookColumn_ == SIZE_MAX || builtBook_ == style.book) return;
    glyphs_.resize(historyGlyphs_);
    runs_.resize(historyRuns_);
    for (int form = 0; form < chart::kNumberForms; ++form) {
        size_t i = bookColumn_;
        for (const auto &cell : style.book->cells) {
            runOfCell_[size_t(form)][i] = -1;
            appendRun(cell, i, form, atlas, style);
            i += cells.grid.columns;
        }
    }
    builtBook_ = style.book;
}

bool HeatmapLabelLayout::visibleWindow(const LabelCells &cells, const TimeAxisMapping &mapping, Window &w) const {
    const auto &grid = cells.grid;
    const double tf = double(grid.tfMs), tick = grid.tick;
    const double viewLo = mapping.viewStartMs, viewHi = mapping.viewEndMs;
    const double priceLo = mapping.viewMinPrice, priceHi = mapping.viewMaxPrice;
    if (!finite(viewLo) || !finite(viewHi) || !(viewHi > viewLo) || !finite(priceLo) || !finite(priceHi) ||
        !(priceHi > priceLo))
        return false;
    const int64_t firstBucket = grid.firstBucket, endBucket = grid.firstBucket + int64_t(grid.columns);
    w.c0 = std::max(firstBucket, int64_t(std::floor(viewLo / tf)));
    w.c1 = std::min(endBucket, int64_t(std::ceil(viewHi / tf)));
    const int64_t firstBin = grid.firstBin, endBin = grid.firstBin + int64_t(grid.rows);
    w.b0 = std::max(firstBin, int64_t(std::floor(priceLo / tick)));
    w.b1 = std::min(endBin, int64_t(std::ceil(priceHi / tick)));
    if (w.c1 <= w.c0 || w.b1 <= w.b0) return false;
    w.cellW = std::abs(mapping.timeToScreenX(double(w.c0 + 1) * tf) - mapping.timeToScreenX(double(w.c0) * tf));
    w.cellH = std::abs(mapping.priceToScreenY(double(w.b0) * tick) - mapping.priceToScreenY(double(w.b0 + 1) * tick));
    return true;
}

// The one test of which cells want a label, for the decision and for placement: coloured
// exactly as heatmap_display.frag ((code - codeFloor) / range > 0), with text, in a column
// that shows the labels' picture, and whose label can draw at all: its smallest box (the
// narrowest form at the rule's smallest size, centred in the cell) lies inside the
// drawRect and off every occlusion rect. A cell outside the drawRect, cut by its edge
// through that box, or behind a footprint card or the footer band wants none, so it
// cannot compact or hide the labels that are visible.
bool HeatmapLabelLayout::wanted(const LabelCells &cells, const Window &w, int64_t c, int64_t b, const QRectF &clip,
                                const LabelStyle &style, const std::vector<uint8_t> *columns, bool count) {
    const auto &grid = cells.grid;
    const size_t row = size_t(grid.firstBin + int64_t(grid.rows) - 1 - b); // LabelCells: highest price first
    const size_t column = size_t(c - grid.firstBucket), index = row * grid.columns + column;
    const int32_t full = runOfCell_[0][index];
    if (full < 0) return false;
    if (!(float(runs_[size_t(full)].code & 0x7fffu) - window_.floor > 0.0f)) return false;
    if (columns && (columns->size() != grid.columns || !(*columns)[column])) {
        if (count) ++stats_.unmatched;
        return false;
    }
    const size_t x = size_t(c - w.c0), y = size_t(w.b1 - 1 - b);
    // Rows shorter than the rule's hard minimum hold no text at any size: skip the geometry.
    if (rowY_[y + 1] - rowY_[y] < style.rule.minCellHeight()) return false;
    if (!blocked_.empty() && blocked_[y * (columnX_.size() - 1) + x]) return false;
    // The narrowest available form at the rule's smallest size, placed exactly as place() does.
    const int32_t compact = runOfCell_[chart::kNumberForms - 1][index];
    const int32_t narrowest = compact >= 0 && runs_[size_t(compact)].boxWidth < runs_[size_t(full)].boxWidth ? compact : full;
    return placeable(placeLabel(runs_[size_t(narrowest)], x, y, minScale_, dpr_).box, clip, style);
}

// The snapped glyph-quad rectangle of a label (atlas padding included) at `scale`: centred in
// its cell horizontally, the digits' ink centred between the cell's snapped edges, on a device pixel.
HeatmapLabelLayout::Placed HeatmapLabelLayout::placeLabel(const Run &run, size_t x, size_t y, double scale,
                                                          double dpr) const {
    const double cx = (columnX_[x] + columnX_[x + 1]) * 0.5;
    const double width = double(run.boxWidth) * scale;
    Placed p;
    p.left = snap(cx - width * 0.5, dpr);
    const double cellTop = rowY_[y], cellBottom = rowY_[y + 1];
    const double ink = double(digitBottom_ - digitTop_) * scale;
    p.baseline = cellTop + snap((cellBottom - cellTop - ink) * 0.5 - double(digitTop_) * scale, dpr);
    p.box = QRectF(p.left, p.baseline + double(run.top) * scale, width, double(run.bottom - run.top) * scale);
    return p;
}

// Inside the drawRect and off every occlusion rect.
bool HeatmapLabelLayout::placeable(const QRectF &box, const QRectF &clip, const LabelStyle &style) {
    if (box.left() < clip.left() || box.top() < clip.top() || box.right() > clip.right() || box.bottom() > clip.bottom())
        return false;
    return std::none_of(style.occlusion.begin(), style.occlusion.end(),
                        [&](const QRectF &card) { return card.intersects(box); });
}

// Once per frame: the most glyphs of any wanted label, per form, decides the layer's text;
// a form whose glyphs for every wanted label exceed the budget is not drawn at all.
void HeatmapLabelLayout::decide(const LabelCells &cells, const Window &w, const ChartTextAtlas &atlas, double dpr,
                                const QRectF &clip, const LabelStyle &style, const std::vector<uint8_t> *columns) {
    const auto &grid = cells.grid;
    const int64_t endBin = grid.firstBin + int64_t(grid.rows);
    chart::ChartTextDemand demand;
    demand.forms = chart::kNumberForms;
    std::array<size_t, chart::kNumberForms> total{};
    for (int64_t b = w.b0; b < w.b1; ++b) {
        const size_t row = size_t(endBin - 1 - b);
        for (int64_t c = w.c0; c < w.c1; ++c) {
            if (!wanted(cells, w, c, b, clip, style, columns, true)) continue;
            ++stats_.wanted;
            const size_t index = row * grid.columns + size_t(c - grid.firstBucket);
            for (size_t f = 0; f < total.size(); ++f) {
                const int32_t run = runOfCell_[f][index];
                if (run < 0) continue;
                const int count = runs_[size_t(run)].count;
                demand.glyphs[f] = std::max(demand.glyphs[f], count);
                total[f] += size_t(count);
            }
        }
    }
    if (!stats_.wanted) return; // nothing to show: keep the decision for the next frame
    demand.withinBudget = 0;
    for (size_t f = 0; f < total.size(); ++f)
        if (total[f] <= style.maxGlyphs) demand.withinBudget |= 1u << f;
    const double advance = double(atlas.glyph(QChar('0')).advance) / double(atlas.fontPx());
    const chart::ChartTextView view{w.cellW, w.cellH, dpr, style.rule};
    // Zoom glides can pass through dozens of fractional sizes between two clicks.
    // Retain only the two neighbouring rest decisions. The same fit rule still
    // checks every current label and the glyph budget, even on a reversal.
    if (!style.zoomTransition) {
        if (sameScale(view, settled_.view)) {
            fit_ = settled_;
        } else {
            // A former off decision must not hide text that now fits when
            // approaching from a wider cell inside the hysteresis band.
            if (prior_.on && sameScale(view, prior_.view) &&
                (!fit_.on || prior_.form < fit_.form || (prior_.form == fit_.form && prior_.sizePx > fit_.sizePx)))
                fit_ = prior_;
            prior_ = settled_;
        }
    }
    fit_ = chart::decideText(view, advance, demand, fit_);
    if (!style.zoomTransition) settled_ = fit_;
}

void HeatmapLabelLayout::edges(const LabelCells &cells, const Window &w, const TimeAxisMapping &mapping, double dpr) {
    const double tf = double(cells.grid.tfMs), tick = cells.grid.tick;
    columnX_.clear();
    for (int64_t c = w.c0; c <= w.c1; ++c) columnX_.push_back(mapping.timeToScreenX(double(c) * tf));
    rowY_.clear();
    for (int64_t b = w.b1; b >= w.b0; --b) rowY_.push_back(snap(mapping.priceToScreenY(double(b) * tick), dpr));
}

QRectF HeatmapLabelLayout::cellRect(size_t x, size_t y, const QRectF &clip) const {
    return QRectF(QPointF(columnX_[x], rowY_[y]), QPointF(columnX_[x + 1], rowY_[y + 1])).intersected(clip);
}

// Once per frame: marks the window cells each candle stroke touches, so wanted() reads one
// byte per cell instead of testing every stroke. The edges only narrow the search, one cell
// wider on each side than the stroke (rounding); QRectF::intersects decides every cell.
void HeatmapLabelLayout::blockCandleCells(const QRectF &clip, const LabelStyle &style) {
    blocked_.clear();
    const size_t columns = columnX_.size() - 1, rows = rowY_.size() - 1;
    bool tall = false; // wanted() reads the marks only in rows that can hold text
    for (size_t y = 0; y < rows && !tall; ++y) tall = !(rowY_[y + 1] - rowY_[y] < style.rule.minCellHeight());
    if (style.candles.empty() || !tall) return;
    blocked_.assign(columns * rows, 0);
    // The cells [first, end) whose span may touch [a, b], from ascending edges.
    const auto range = [](const std::vector<double> &edges, double a, double b) {
        const size_t cells = edges.size() - 1;
        if (!finite(a) || !finite(b)) return std::pair<size_t, size_t>{0, cells};
        const auto [lo, hi] = std::minmax(a, b);
        const size_t from = size_t(std::lower_bound(edges.begin(), edges.end(), lo) - edges.begin());
        const size_t to = size_t(std::upper_bound(edges.begin(), edges.end(), hi) - edges.begin());
        return std::pair<size_t, size_t>{from > 2 ? from - 2 : 0, std::min(cells, to + 1)};
    };
    for (const auto &stroke : style.candles) {
        const auto [x0, x1] = range(columnX_, stroke.left(), stroke.right());
        const auto [y0, y1] = range(rowY_, stroke.top(), stroke.bottom());
        for (size_t y = y0; y < y1; ++y)
            for (size_t x = x0; x < x1; ++x)
                if (auto &mark = blocked_[y * columns + x]; !mark) mark = stroke.intersects(cellRect(x, y, clip));
    }
}

void HeatmapLabelLayout::place(const LabelCells &cells, const Window &w, double dpr, const QRectF &clip,
                              const LabelStyle &style, std::vector<ChartGlyphInstance> &out,
                              const std::vector<uint8_t> *columns) {
    const auto &grid = cells.grid;
    const int64_t endBin = grid.firstBin + int64_t(grid.rows);
    const auto &runOfCell = runOfCell_[size_t(fit_.form)];
    const auto &palette = style.palette;
    for (int64_t b = w.b1 - 1; b >= w.b0; --b) {
        const size_t rowIndex = size_t(w.b1 - 1 - b), row = size_t(endBin - 1 - b);
        for (int64_t c = w.c0; c < w.c1; ++c) {
            const size_t column = size_t(c - grid.firstBucket), index = row * grid.columns + column;
            if (runOfCell[index] < 0 || !wanted(cells, w, c, b, clip, style, columns, false)) continue;
            const Run &run = runs_[size_t(runOfCell[index])];
            // Position clipping: a wanted label whose chosen-size box the edge or a card cuts is
            // dropped on its own (not a fit failure).
            const Placed p = placeLabel(run, size_t(c - w.c0), rowIndex, unitScale_, dpr);
            if (!placeable(p.box, clip, style)) continue;
            const double left = p.left, snapped = p.baseline;
            if (out.size() + run.count > style.maxGlyphs) {
                ++stats_.droppedBudget;
                continue;
            }
            QColor color = QColor::fromRgba(kLightText);
            if (palette) {
                const auto rgba = legacyRecordingColor(run.code, window_, *palette, style.opacity);
                if (darkInk(rgba)) color = QColor::fromRgba(kDarkText);
            }
            for (uint32_t k = run.first; k < run.first + run.count; ++k) {
                const auto &g = glyphs_[k];
                ChartGlyphInstance glyph;
                glyph.rect = QRectF(left + double(g.left) * unitScale_, snapped + double(g.top) * unitScale_,
                                    double(g.width) * unitScale_, double(g.height) * unitScale_);
                glyph.uv = g.uv;
                glyph.color = color;
                glyph.debugAnchor = QPointF(left, snapped); // the label's left edge and baseline (tests, debug overlay)
                out.push_back(glyph);
            }
            ++stats_.labels;
        }
    }
}

void HeatmapLabelLayout::layout(const std::shared_ptr<const LabelCells> &cells, const ChartTextAtlas &atlas,
                                const TimeAxisMapping &mapping, double dpr, const LabelStyle &style,
                                std::vector<ChartGlyphInstance> &out, const std::vector<uint8_t> *columns) {
    out.clear();
    const uint64_t rebuilds = stats_.rebuilds;
    stats_ = {};
    stats_.rebuilds = rebuilds;
    if (!cells || !atlas.isBuilt() || atlas.fontPx() <= 0 || !mapping.valid || !(dpr > 0) ||
        mapping.drawRect.isEmpty())
        return;
    const auto &grid = cells->grid;
    if (!(grid.tfMs > 0) || !(grid.tick > 0) || !grid.columns || !grid.rows ||
        cells->cells.size() != size_t(grid.columns) * grid.rows)
        return;
    size_t bookColumn = SIZE_MAX;
    if (style.book) {
        const auto &book = style.book->grid;
        const auto x = uint64_t(book.firstBucket) - uint64_t(grid.firstBucket);
        if (book.columns != 1 || x >= grid.columns || book.tfMs != grid.tfMs || book.tick != grid.tick ||
            book.firstBin != grid.firstBin || book.rows != grid.rows || style.book->cells.size() != grid.rows) return;
        bookColumn = size_t(x);
    }
    if (cells != built_ || bookColumn != bookColumn_ || &atlas != builtAtlas_ ||
        atlas.image().cacheKey() != builtAtlasKey_ || style.usd != builtUsd_ ||
        style.currencySymbol != builtCurrencySymbol_) {
        bookColumn_ = bookColumn;
        rebuild(*cells, atlas, style);
        built_ = cells;
        builtAtlas_ = &atlas;
        builtAtlasKey_ = atlas.image().cacheKey();
        builtUsd_ = style.usd;
        builtCurrencySymbol_ = style.currencySymbol;
    }
    refreshBook(*cells, atlas, style);
    // A new symbol, timeframe, tick or currency mode decides afresh.
    const auto &key = cells->key;
    if (scope_.asset != key.asset || scope_.tfMs != int64_t(grid.tfMs) || scope_.tickUnits != key.tickUnits ||
        scope_.priceScale != key.priceScale || scope_.usd != style.usd || scope_.currencySymbol != style.currencySymbol ||
        (settled_.view.dpr > 0 && (settled_.view.rule != style.rule || settled_.view.dpr != dpr))) {
        scope_ = {key.asset, int64_t(grid.tfMs), key.tickUnits, key.priceScale, style.usd, style.currencySymbol};
        fit_ = settled_ = prior_ = {};
    }
    Window w;
    if (runs_.empty() || !visibleWindow(*cells, mapping, w)) return;
    edges(*cells, w, mapping, dpr);
    blockCandleCells(mapping.drawRect, style);
    minScale_ = style.rule.minPx / double(atlas.fontPx());
    dpr_ = dpr;
    window_ = windowAtTick(style.window, grid.tick, style.tick); // the cells' tick, as the node draws them
    decide(*cells, w, atlas, dpr, mapping.drawRect, style, columns);
    if (!stats_.wanted) return;
    if (!fit_.on) {
        stats_.hidden = stats_.wanted;
        return;
    }
    unitScale_ = fit_.sizePx / double(atlas.fontPx());
    place(*cells, w, dpr, mapping.drawRect, style, out, columns);
    stats_.glyphs = out.size();
    stats_.sizePx = stats_.labels ? fit_.sizePx : 0;
    stats_.form = fit_.form;
}
} // namespace heatmap::gpu
