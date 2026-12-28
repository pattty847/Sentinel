// The live edge in HeatmapTileNode. GPU cases run on the selected QRhi backend (lab::HeadlessRhi /
// OffscreenQuick) and skip cleanly when it cannot create a QRhi with compute.
// Deterministic: hand-made SpanSets and LiveSnapshots (the fake controller, built
// with the production composer and GPU source builder), or the real controller on
// FakeChunkTransport with a manual build executor and an injected clock.
//
// The oracle for drawn cells is the CPU kernel twin: every minute of the
// recording composed at the timeframe with the forming bucket kept
// (TimeComposer forming), binned per source (tiles::buildCells = binColumn per
// column) and combined with the fill rule (tiles::fillVeiled). Whatever bin
// draws a bucket (span or live), its GPU cells must equal that oracle.
#include "HeatmapNodeFixtures.hpp"
#include "HeatmapNodeScene.hpp"
#include "protocol/SentinelStreamClient.hpp" // shared-frame metatype
#include "../servermodel/FakeChunkTransport.hpp"
#include "heatmap/BinCell.hpp"
#include "heatmap/TimeComposer.hpp"
#include "lab/RhiBackend.hpp"
#include "render/heatmap/HeatmapCellQuery.hpp"
#include "render/heatmap/HeatmapLabelMatch.hpp"
#include <QEvent>
#include <QGuiApplication>
#include <gtest/gtest.h>
#include <rhi/qrhi.h>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <set>
#include <thread>

namespace {
using namespace heatmap;
using namespace heatmap::gpu;
using namespace nodefx;
using Segment = HeatmapTileStats::Segment;
constexpr int64_t minute = kMinuteMs;
const std::string kSymbol = "BTC-USD";

int64_t ceilTo(int64_t t, int64_t step) { return recording::floorDiv(t + step - 1, step) * step; }

// The open minute as the recorder publishes it: observed for `observed` ms; rows
// from `partialFromPrice` up were covered for only half of that (they veil);
// every other covered row is observed the whole time (a row without an entry is a
// real zero).
void makePartial(SparseColumn &column, uint64_t observed, int64_t partialFromPrice) {
    column.observedMs = observed;
    column.flags |= recording::kPartial | recording::kProvisional;
    for (auto &n : column.native) {
        n.observedMs = observed;
        const int64_t split = partialFromPrice * 100 / n.grid.rowTickUnits; // absolute native row
        for (auto &side : n.coverage) {
            std::vector<CoverageRun> runs;
            for (const auto &run : side) {
                if (run.lo < split) runs.push_back({run.lo, std::min(run.hi, split - 1), observed});
                if (run.hi >= split) runs.push_back({std::max(run.lo, split), run.hi, observed / 2});
            }
            side = std::move(runs);
        }
        std::erase_if(n.entries, [&](const SparseEntry &e) { return n.baseRow + int64_t(e.row()) >= split; });
    }
}

// The recording both the chunks and the live edge serve: deterministic minutes per
// source (HeatmapNodeFixtures), so a minute has the same value wherever it comes from.
struct Recording {
    Shape shape;
    int64_t partialFromPrice = 100'040; // rows of the open minute above this are partly covered
    uint64_t revision = 1;               // minute sizes (a later revision changes every value)
    // [from, open + 1 min): full minutes, then the open minute observed `observed` ms.
    SparseColumns minutes(const std::string &source, int64_t from, int64_t open, uint64_t observed) const {
        auto out = minuteColumns(source, from, open + minute, revision, shape);
        if (observed < uint64_t(minute) && !out.columns.empty() && out.columns.back().bucketStartMs == open)
            makePartial(out.columns.back(), observed, partialFromPrice);
        validate(out);
        return out;
    }
    // Every minute in [from, open + 1 min) composed at tf with the forming bucket.
    SparseColumns composed(const std::string &source, int64_t tf, int64_t from, int64_t open, uint64_t observed) const {
        const auto all = minutes(source, from, open, observed);
        ComposeOptions o;
        o.startMs = from;
        o.endMs = ceilTo(open + minute, tf);
        o.forming = true;
        const SparseColumns *level = &all;
        return compose(std::span<const SparseColumns *const>(&level, 1), tf, o);
    }
};

// Span builds of an open chunk: minutes before `cutoff` (E = the last complete
// bucket end), as the controller builds them from the stored chunks.
struct Spans {
    Recording rec;
    FakeSpans fake; // assembles SpanSets; availability set per step
    std::map<std::tuple<int64_t, int64_t, std::string, int64_t>, SpanSourceBuildPtr> builds;
    HeldChunks held; // the chunks of the builds (the label oracle reads them)
    SpanSourceBuildPtr build(int64_t tf, int64_t tile, const std::string &source, int64_t cutoff) {
        auto &slot = builds[{tf, tile, source, cutoff}];
        if (slot) return slot;
        const SpanId span{kSymbol, tf, tile};
        SpanSourceInput input;
        input.key = {span, source, std::clamp(fake.availableStartMs, span.startMs(), span.endMs()),
                     std::clamp(fake.availableEndMs, span.startMs(), span.endMs()), 100,
                     uint64_t(cutoff) * 31 + uint64_t(tile) * 7 + uint64_t(tf), {}};
        for (int64_t h = recording::floorDiv(span.startMs(), kHourMs) * kHourMs; h < span.endMs(); h += kHourMs) {
            if (h >= cutoff || h + kHourMs <= fake.availableStartMs) continue;
            const int64_t through = std::min(h + kHourMs, cutoff);
            auto chunk = std::make_shared<StoredChunk>();
            chunk->key = {kSymbol, source, kMinuteMs, h};
            auto columns = minuteColumns(source, h, through, rec.revision, rec.shape);
            columns.endMs = h + kHourMs; // the chunk's extent; scanned only through the cutoff
            chunk->columns = std::make_shared<const SparseColumns>(std::move(columns));
            chunk->sealed = through == h + kHourMs;
            chunk->committedThroughMs = through;
            chunk->generation = uint64_t(through / minute) + (rec.revision - 1) * 1'000'000'000; // new values, new generation
            chunk->contentHash = chunk->generation;
            chunk->bytes = sparseBytes(*chunk->columns);
            input.key.generations.push_back({kSymbol, source, kMinuteMs, h, chunk->generation, chunk->sealed});
            held[chunk->key] = chunk;
            input.chunks.push_back(std::move(chunk));
        }
        std::sort(input.key.generations.begin(), input.key.generations.end());
        slot = buildSpanSource(input);
        return slot;
    }
    FakeSpans::Span span(int64_t tf, int64_t tile, int64_t cutoff, SpanRank rank = {SpanTier::Visible, 0}) {
        return {tile, rank, {build(tf, tile, kCoarse, cutoff), build(tf, tile, kFine, cutoff)}, tf};
    }
    // The live window [L, open + 1 min) at tf, as the controller publishes it.
    std::shared_ptr<const LiveSnapshot> live(int64_t tf, int64_t L, int64_t open, uint64_t observed, uint64_t version,
                                             uint64_t serial = 1) const {
        auto out = std::make_shared<LiveSnapshot>();
        out->version = version;
        out->serial = serial;
        out->symbol = kSymbol;
        out->tfMs = tf;
        out->resolution.tfMs = tf;
        out->resolution.priceScale = 100;
        for (const auto *source : {&kCoarse, &kFine}) {
            LiveSourceSnapshot s;
            s.source = *source;
            s.revision = version;
            s.startMs = L;
            s.openEndMs = open + minute;
            s.columns = std::make_shared<const SparseColumns>(rec.composed(*source, tf, L, open, observed));
            s.gpu = std::make_shared<const GpuSource>(buildGpuSource(*s.columns));
            const auto summary = summarizeResolution(*s.columns, s.source, tf, L, ceilTo(open + minute, tf), 100);
            for (const auto &column : summary.columns)
                for (const auto &c : column.sources)
                    if (c.commonUnits > 0) s.commonUnits = s.commonUnits ? std::lcm(s.commonUnits, c.commonUnits) : c.commonUnits;
            mergeResolution(out->resolution, summary);
            out->sources.push_back(std::move(s));
        }
        std::sort(out->sources.begin(), out->sources.end(),
                  [](const auto &a, const auto &b) { return a.commonUnits > b.commonUnits; });
        return out;
    }
};

std::vector<Segment> layer0(const HeatmapTileStats &stats) {
    auto all = stats.segments();
    std::erase_if(all, [](const Segment &s) { return s.layer != 0; });
    return all;
}
// Every bucket of [lo, hi) is drawn by exactly one current-picture segment (a
// span bin, the live bin or the loading hatch). Returns the violations.
std::vector<std::string> bucketsNotOnce(const std::vector<Segment> &segments, int64_t tf, int64_t lo, int64_t hi) {
    std::vector<std::string> out;
    for (int64_t b = lo; b < hi; b += tf) {
        const int64_t mid = b + tf / 2;
        int n = 0;
        for (const auto &s : segments) n += s.loMs <= mid && mid < s.hiMs;
        if (n != 1) out.push_back("bucket +" + std::to_string((b - lo) / tf) + " drawn " + std::to_string(n) + "x");
    }
    return out;
}
// The end of the time the current picture draws from data (span or live) starting at lo.
int64_t dataCoverageEnd(const std::vector<Segment> &segments, int64_t lo) {
    std::vector<std::pair<int64_t, int64_t>> data;
    for (const auto &s : segments)
        if (s.kind != Segment::Loading) data.emplace_back(s.loMs, s.hiMs);
    std::sort(data.begin(), data.end());
    int64_t end = lo;
    for (const auto &[a, b] : data)
        if (a <= end) end = std::max(end, b);
    return end;
}

// Compares the cells of every bucket the current picture draws from a bin with
// the oracle (all minutes composed at tf with the forming bucket, binned per
// source, fill rule). Returns the number of buckets compared; counts mismatches.
struct OracleCheck {
    size_t buckets = 0, liveBuckets = 0, mismatches = 0;
    std::string first;
};
OracleCheck checkCells(const Recording &rec, const HeatmapCellCapture &capture, const std::vector<Segment> &segments,
                       int64_t tf, int64_t from, int64_t open, uint64_t observed) {
    OracleCheck out;
    std::map<std::string, SparseColumns> composed;
    for (const auto *source : {&kCoarse, &kFine}) composed[*source] = rec.composed(*source, tf, from, open, observed);
    for (const auto &segment : segments) {
        if (segment.kind == Segment::Loading) continue;
        for (int64_t b = std::max(ceilTo(segment.loMs, tf), from); b < segment.hiMs; b += tf) {
            const int64_t bucket = b / tf;
            for (const auto &block : capture.blocks) {
                if (block.bin != segment.bin || bucket < block.grid.firstBucket ||
                    bucket >= block.grid.firstBucket + int64_t(block.grid.columns))
                    continue;
                const auto &data = block.result->data;
                if (data.size() != qsizetype(uint64_t(block.grid.columns) * block.grid.rows * 4)) {
                    ++out.mismatches;
                    out.first = "readback size";
                    continue;
                }
                tiles::TileGrid grid;
                grid.tfMs = tf;
                grid.tile = tiles::tileOfBucket(bucket);
                grid.firstBucket = tiles::tileFirstBucket(grid.tile);
                grid.tickUnits = int64_t(std::llround(block.grid.displayTick * 100));
                grid.tick = block.grid.displayTick;
                grid.firstBin = block.grid.firstBin;
                grid.rows = block.grid.rows;
                auto oracle = tiles::buildCells(composed[kCoarse], grid, {});
                tiles::fillVeiled(oracle, tiles::buildCells(composed[kFine], grid, {}));
                const auto *cells = reinterpret_cast<const uint32_t *>(data.constData());
                const size_t gpuColumn = size_t(bucket - block.grid.firstBucket);
                const size_t oracleColumn = size_t(bucket - grid.firstBucket);
                for (uint32_t r = 0; r < grid.rows; ++r) {
                    const uint32_t g = cells[size_t(r) * block.grid.columns + gpuColumn];
                    const uint32_t o = oracle[size_t(r) * grid.columns + oracleColumn];
                    const bool bad = tiles::cellState(g) != tiles::cellState(o) ||
                                     (tiles::cellState(o) == tiles::kCellValid && (g & 0xffffu) != (o & 0xffffu));
                    if (bad && out.first.empty())
                        out.first = std::string(block.live ? "live" : "span") + " bucket " + std::to_string(bucket) +
                                    " row " + std::to_string(r) + " gpu state " + std::to_string(tiles::cellState(g)) +
                                    " oracle state " + std::to_string(tiles::cellState(o));
                    out.mismatches += bad;
                }
                ++out.buckets;
                out.liveBuckets += block.live;
            }
        }
    }
    return out;
}

class LiveNode : public testing::Test {
protected:
    Spans spans;
    std::unique_ptr<Scene> scene;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        scene = std::make_unique<Scene>();
        ASSERT_TRUE(scene->create(QSize(480, 200))) << scene->error.toStdString();
        spans.fake.availableStartMs = kEpoch;
        auto &f = scene->host->frame;
        f.tickUnits = 500; // $5: both sources build it (the fine one fills the coarse gaps)
        f.view.priceLo = 99'800;
        f.view.priceHi = 100'200;
        f.crossfadeMs = 0;
    }
    HeatmapTileNode::Frame &frame() { return scene->host->frame; }
    const HeatmapTileStats &stats() const { return *scene->host->stats; }
    bool render(int n = 1) {
        for (int i = 0; i < n; ++i)
            if (!scene->frame()) return false;
        return true;
    }
    // Shows SpanSet + LiveSnapshot: the spans of `tiles` built through `cutoff`
    // and the live window [L, open + 1 min) with the open minute observed `observed`.
    void show(int64_t tf, std::vector<int64_t> tileList, int64_t cutoff, int64_t L, int64_t open, uint64_t observed,
              uint64_t version) {
        spans.fake.availableEndMs = open + minute;
        std::vector<FakeSpans::Span> list;
        for (const int64_t t : tileList) list.push_back(spans.span(tf, t, cutoff));
        frame().tfMs = tf;
        frame().spans = spans.fake.set(tf, std::move(list));
        frame().live = version ? spans.live(tf, L, open, observed, version) : nullptr;
    }
};

// ---------------------------------------------------------------- draw clip
// E/L clip and the live oracle: the span bin draws before its complete end E,
// the live bin [max(L, E), open end), a gap [E, L) draws loading, and every
// bucket in view comes from exactly one of them. Whichever bin draws a bucket,
// its GPU cells equal binColumn over compose(all minutes, forming) with the fill
// rule, at 1m (live window across a tile boundary) and 5m, at $5 and $1.
TEST_F(LiveNode, DrawClipCoversEachBucketOnceAndMatchesTheComposedOracle) {
    struct Case {
        int64_t tf, tileOffset, cutoffBack, liveBack, openAhead;
        uint64_t observed;
        const char *what;
    };
    // T: a tile boundary. E = T - cutoffBack, L = T - liveBack, open minute at T + openAhead.
    const std::vector<Case> cases{
        {minute, 2, 3 * minute, 6 * minute, minute, 25'000, "1m, L < E (overlap), window across the tile edge"},
        {minute, 2, 3 * minute, minute, minute, 25'000, "1m, L > E (gap draws loading)"},
        {5 * minute, 1, 10 * minute, 15 * minute, 3 * minute, 40'000, "5m, forming bucket of 3.7 minutes"},
    };
    for (const auto &c : cases) {
        for (const int64_t tick : {500, 100}) {
            SCOPED_TRACE(std::string(c.what) + " tick=" + std::to_string(tick));
            const int64_t tf = c.tf, T = kEpoch + c.tileOffset * tiles::kTileColumns * tf;
            const int64_t E = T - c.cutoffBack, L = T - c.liveBack, open = T + c.openAhead;
            const int64_t tileBefore = tiles::tileOfBucket(T / tf) - 1;
            const int64_t viewLo = T - 24 * tf, viewHi = T + 8 * tf;
            frame().tickUnits = tick;
            frame().view.timeLoMs = double(viewLo);
            frame().view.timeHiMs = double(viewHi);
            show(tf, {tileBefore, tileBefore + 1}, E, L, open, c.observed, 1); // the open tile too (E = its start)
            ASSERT_TRUE(render(3));
            frame().capture = std::make_shared<HeatmapCellCapture>();
            ASSERT_TRUE(render());
            const auto capture = frame().capture;
            frame().capture.reset();
            const auto segments = layer0(stats());
            const int64_t liveEnd = ceilTo(open + minute, tf);
            // The pure clip consumed by labels equals the actual node's
            // pieces, including its timeframe-rounded live end.
            std::vector<DrawSpan> clipSpans;
            for (const auto& span : frame().spans->spans) {
                int64_t complete = INT64_MAX;
                for (const auto& source : span.sources) if (source.build)
                    complete = std::min(complete, source.build->completeEndMs);
                if (complete != INT64_MAX) clipSpans.push_back({uint64_t(span.id.tile), span.id.tile, tf, complete});
            }
            const std::vector<DrawLive> clipLive{{0, tf, L, liveEnd}};
            for (const auto& piece : drawPieces(clipSpans, clipLive, tf)) {
                if (piece.hiMs <= piece.loMs) continue;
                EXPECT_EQ(std::count_if(segments.begin(), segments.end(), [&](const auto& s) {
                    return s.kind == (piece.live ? Segment::Live : Segment::Span) &&
                           s.loMs == piece.loMs && s.hiMs == piece.hiMs;
                }), 1);
            }
            const auto notOnce = bucketsNotOnce(segments, tf, viewLo, liveEnd);
            EXPECT_TRUE(notOnce.empty()) << notOnce.size() << " buckets, first: " << (notOnce.empty() ? "" : notOnce[0]);
            // The live bin starts at max(L, E); a gap [E, L) is loading.
            int64_t liveLo = INT64_MAX, liveHi = 0, loading = 0;
            for (const auto &s : segments) {
                if (s.kind == Segment::Live) { liveLo = std::min(liveLo, s.loMs); liveHi = std::max(liveHi, s.hiMs); }
                if (s.kind == Segment::Loading && s.hiMs > viewLo && s.loMs < liveEnd) loading += s.hiMs - s.loMs;
            }
            EXPECT_EQ(liveLo, std::max(L, E));
            EXPECT_EQ(liveHi, liveEnd) << "the forming bucket is drawn by the live bin";
            EXPECT_EQ(loading, std::max<int64_t>(0, L - E)) << "only the gap [E, L) draws loading";
            EXPECT_EQ(stats().liveDrawFromMs.load(), std::max(L, E));
            const auto check = checkCells(spans.rec, *capture, segments, tf, viewLo, open, c.observed);
            EXPECT_EQ(check.mismatches, 0u) << check.first;
            EXPECT_GE(check.buckets, size_t((liveEnd - viewLo) / tf - std::max<int64_t>(0, L - E) / tf));
            EXPECT_EQ(check.liveBuckets, size_t((liveEnd - std::max(L, E)) / tf));
            EXPECT_EQ(stats().errors.load(), 0u);
        }
    }
}

// The extension (Frame::extendLive, owner 2026-12-08): the newest live column drawn forward
// from the live bin's end to the right edge of the rect, the empty future area. Off: that
// area is the background. On: every pixel of it repeats, row by row, the newest column's
// pixel just left of the live edge (same tick, rows, palette and brightness), nothing left
// of the live edge changes, and a new live version (the open minute moves on) moves the
// extension to the new end and its newest column, with no buffer created after the first.
TEST_F(LiveNode, TheExtensionRepeatsTheNewestLiveColumnToTheRightEdge) {
    const int64_t tf = minute, T = kEpoch + 2 * tiles::kTileColumns * tf;
    const int64_t E = T - 3 * minute, L = T - 6 * minute;
    const int64_t tileBefore = tiles::tileOfBucket(T / tf) - 1;
    const int64_t viewLo = T - 24 * tf, viewHi = T + 16 * tf; // 40 columns of 12 px
    frame().view.timeLoMs = double(viewLo);
    frame().view.timeHiMs = double(viewHi);
    const auto xOf = [&](int64_t t) { return int(std::lround(double(t - viewLo) / double(viewHi - viewLo) * 480.0)); };
    const auto picture = [&](int64_t open, uint64_t version, bool extend) {
        frame().extendLive = extend;
        show(tf, {tileBefore, tileBefore + 1}, E, L, open, 25'000, version);
        for (int i = 0; i < 8 && (i < 3 || stats().wantsFrame.load()); ++i) EXPECT_TRUE(render());
        return scene->image.convertToFormat(QImage::Format_RGBA8888);
    };
    for (const int64_t open : {T + minute, T + 2 * minute}) {
        SCOPED_TRACE(open - T);
        const uint64_t version = uint64_t((open - T) / minute);
        const int64_t liveEnd = open + minute;
        const QImage off = picture(open, version, false);
        EXPECT_EQ(stats().extendFromMs.load(), 0);
        EXPECT_EQ(stats().extendBucket.load(), -1);
        const int edge = xOf(liveEnd);
        ASSERT_GT(edge, 0);
        ASSERT_LT(edge + 12, off.width());
        for (int y = 0; y < off.height(); ++y)
            for (int x = edge; x < off.width(); ++x)
                ASSERT_EQ(off.pixel(x, y), qRgba(0, 0, 0, 255)) << "off: the future area is empty at " << x << "," << y;
        const uint64_t created = stats().liveBufferCreations.load();
        const QImage on = picture(open, version, true);
        EXPECT_EQ(stats().extendFromMs.load(), liveEnd);
        EXPECT_EQ(stats().extendBucket.load(), liveEnd / tf - 1) << "the newest column";
        EXPECT_EQ(stats().liveEndMs.load(), liveEnd);
        int lit = 0, wrong = 0, moved = 0;
        for (int y = 0; y < on.height(); ++y) {
            // The newest column's 12 pixels of this row: one colour, or the two of a hatch
            // (a veiled row of the partial open minute: screen-space stripes).
            std::set<QRgb> newest;
            for (int x = edge - 12; x < edge; ++x) newest.insert(on.pixel(x, y));
            lit += newest.size() == 1 && (qRed(*newest.begin()) | qGreen(*newest.begin()) | qBlue(*newest.begin())) != 0;
            std::set<QRgb> extended;
            for (int x = edge; x < on.width(); ++x) {
                wrong += !newest.count(on.pixel(x, y));
                extended.insert(on.pixel(x, y));
            }
            wrong += extended.size() != newest.size(); // a hatch continues as a hatch
            for (int x = 0; x < edge; ++x) moved += on.pixel(x, y) != off.pixel(x, y);
        }
        EXPECT_GT(lit, on.height() / 10) << "the newest column has data to repeat";
        EXPECT_EQ(wrong, 0) << "every extension pixel repeats its row's newest-column colours";
        EXPECT_EQ(moved, 0) << "nothing left of the live edge changes";
        if (open == T + 2 * minute) EXPECT_EQ(stats().liveBufferCreations.load(), created) << "no new buffers";
        EXPECT_EQ(stats().errors.load(), 0u);
    }
}

// The extension during a zoom transition (coverage mode, review 2026-12-08): rows thinner
// than a pixel blend vertically, and the extension's single column must keep a full
// horizontal weight wherever its index sits in the live grid (here the newest of 23
// columns: a zero-span footprint around 22.5 collapses in float32 and drew nothing).
// Every extension pixel shows a colour of the newest column's interior on its row.
TEST_F(LiveNode, TheExtensionKeepsItsRowsDuringAZoomTransition) {
    const int64_t tf = minute, T = kEpoch + 2 * tiles::kTileColumns * tf;
    const int64_t E = T - 3 * minute, L = T - 20 * minute, open = T + minute, liveEnd = open + minute;
    const int64_t tileBefore = tiles::tileOfBucket(T / tf) - 1;
    const int64_t viewLo = T - 24 * tf, viewHi = T + 16 * tf; // 40 columns of 12 px
    frame().tickUnits = 100;                                    // $1 rows: two per pixel
    frame().view = {double(viewLo), double(viewHi), 99'801.3, 100'201.3};
    frame().coverageGamma = 2.2f;
    frame().extendLive = true;
    show(tf, {tileBefore, tileBefore + 1}, E, L, open, 25'000, 1);
    for (int i = 0; i < 8 && (i < 3 || stats().wantsFrame.load()); ++i) ASSERT_TRUE(render());
    ASSERT_EQ(stats().extendFromMs.load(), liveEnd);
    ASSERT_GE(liveEnd / tf - 1 - L / tf, 17) << "the newest column sits far into the live grid";
    const QImage on = scene->image.convertToFormat(QImage::Format_RGBA8888);
    const int edge = int(std::lround(double(liveEnd - viewLo) / double(viewHi - viewLo) * 480.0));
    const auto near = [](QRgb a, QRgb b) {
        return std::abs(qRed(a) - qRed(b)) <= 2 && std::abs(qGreen(a) - qGreen(b)) <= 2 &&
               std::abs(qBlue(a) - qBlue(b)) <= 2 && std::abs(qAlpha(a) - qAlpha(b)) <= 2;
    };
    int lit = 0, wrong = 0;
    for (int y = 0; y < on.height(); ++y) {
        std::vector<QRgb> newest;
        for (int x = edge - 10; x < edge - 2; ++x) newest.push_back(on.pixel(x, y));
        for (int x = edge + 1; x < on.width(); ++x) {
            const QRgb c = on.pixel(x, y);
            lit += c != qRgba(0, 0, 0, 255);
            wrong += std::none_of(newest.begin(), newest.end(), [&](QRgb n) { return near(c, n); });
        }
    }
    EXPECT_GT(lit, (on.width() - edge) * on.height() / 4) << "the extension draws during the zoom";
    EXPECT_EQ(wrong, 0) << "every extension pixel shows its row's newest-column colour";
    EXPECT_EQ(stats().errors.load(), 0u);
}

// The live edge seam during a zoom transition (owner 2026-11-08: a bright one-pixel
// line left of the now column). In coverage mode a pixel blends every cell under
// its footprint from the grid of the quad that owns its centre; the span bin's
// grid holds the incomplete bucket at its complete end E, so a span quad owning
// the pixel that straddles E blended that bucket in. Across zoom levels and
// sub-pixel offsets, the picture with history complete through E (live from E)
// equals the picture with history one bucket further (live from E + tf), whose
// pixel at E is an ordinary blend of two complete buckets. With the live window
// starting at E (no complete bucket in the live grid before the seam) the pixel
// straddling E shows the live bucket, never a blend with the span's incomplete one.
TEST_F(LiveNode, ZoomTransitionLeavesNoSeamAtTheLiveEdge) {
    struct Case {
        int64_t tf, tileOffset, cutoffBack, liveBack, openAhead;
        const char *what;
    };
    // T: a tile boundary. E = T - cutoffBack, L = T - liveBack, open minute at T + openAhead.
    const std::vector<Case> cases{{minute, 2, 3 * minute, 6 * minute, minute, "1m, L < E"},
                                  {5 * minute, 1, 10 * minute, 15 * minute, 3 * minute, "5m, L < E"},
                                  {minute, 2, 3 * minute, 3 * minute, minute, "1m, L = E"}};
    auto picture = [&](int64_t tf, int64_t cutoff, int64_t L, int64_t open, double lo, double hi, float gamma) {
        frame().view = {lo, hi, 99'801.3, 100'201.3}; // no row edge on a pixel centre
        frame().coverageGamma = gamma;
        const int64_t tile = tiles::tileOfBucket(recording::floorDiv(cutoff, tf));
        show(tf, {tile, tile + 1}, cutoff, L, open, 25'000, 1); // the open tile too
        for (int i = 0; i < 8 && (i < 3 || stats().wantsFrame.load()); ++i) EXPECT_TRUE(render());
        EXPECT_FALSE(stats().wantsFrame.load());
        EXPECT_FALSE(stats().holding.load());
        EXPECT_EQ(stats().fallbackSlots.load() + stats().partialSlots.load(), 0u);
        EXPECT_EQ(stats().liveDrawFromMs.load(), std::max(cutoff, L));
        return scene->image.convertToFormat(QImage::Format_RGBA8888);
    };
    for (const auto &c : cases) {
        const int64_t tf = c.tf, T = kEpoch + c.tileOffset * tiles::kTileColumns * tf;
        const int64_t E = T - c.cutoffBack, L = T - c.liveBack, open = T + c.openAhead;
        for (const double columns : {20.3, 32.4, 47.7, 75.1})
            for (const double offset : {0.0, 0.37, 0.61, 0.93})
                for (const float gamma : {0.0f, 2.2f}) {
                    SCOPED_TRACE(std::string(c.what) + " columns=" + std::to_string(columns) + " offset=" +
                                 std::to_string(offset) + " gamma=" + std::to_string(gamma));
                    const double lo = double(E) - (columns * 0.7 + offset) * double(tf);
                    const double hi = lo + columns * double(tf);
                    const QImage seam = picture(tf, E, L, open, lo, hi, gamma);
                    const int xs = int(std::floor((double(E) - lo) / (hi - lo) * seam.width()));
                    int worst = 0, worstX = -1, worstY = -1;
                    if (L < E) {
                        const QImage ref = picture(tf, E + tf, L, open, lo, hi, gamma);
                        for (int y = 0; y < seam.height(); ++y)
                            for (int x = 0; x < seam.width(); ++x) {
                                const QColor a = seam.pixelColor(x, y), b = ref.pixelColor(x, y);
                                const int d = std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                                                        std::abs(a.blue() - b.blue()), std::abs(a.alpha() - b.alpha())});
                                if (d > worst) { worst = d; worstX = x; worstY = y; }
                            }
                    } else if (gamma != 0.0f) { // at rest the pixel shows the bucket under its centre
                        for (int y = 0; y < seam.height(); ++y) {
                            const QColor a = seam.pixelColor(xs, y), b = seam.pixelColor(xs + 1, y);
                            const int d = std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                                                    std::abs(a.blue() - b.blue())});
                            if (d > worst) { worst = d; worstX = xs; worstY = y; }
                        }
                    }
                    EXPECT_LE(worst, 2) << "pixel (" << worstX << ", " << worstY << "), seam pixel x=" << xs;
                    EXPECT_EQ(stats().errors.load(), 0u);
                }
    }
}

// The same seam with sub-pixel columns (a glide that keeps a 2x scale on a 1x
// screen): E one bucket after a tile start, so the open tile's span piece is
// narrower than the pixel that straddles E and the snap cannot stop inside it.
// Above the book every complete bucket draws the outside-the-book veil (a
// screen-space pattern, identical in both pictures) and only the incomplete
// bucket differs, so the picture with history complete through E equals the one
// with history one bucket further at every pixel, for columns of 0.45 to 1.7 px
// at eight sub-pixel phases.
TEST_F(LiveNode, SubPixelColumnsLeaveNoSeamAtTheLiveEdge) {
    // A tile start that is also an hour start: the tile before E is complete (sealed hours).
    const int64_t lcm = std::lcm(tiles::kTileColumns * minute, kHourMs);
    const int64_t tf = minute, T = (kEpoch + 2 * tiles::kTileColumns * tf + lcm - 1) / lcm * lcm;
    const int64_t E = T + tf, L = T - 4 * tf, open = E + minute;
    const int64_t tile = tiles::tileOfBucket(T / tf);
    auto picture = [&](int64_t cutoff, double lo, double hi) {
        frame().view = {lo, hi, 105'200.7, 105'600.7}; // above the book
        frame().coverageGamma = 2.2f;
        show(tf, {tile - 2, tile - 1, tile}, cutoff, L, open, 25'000, 1);
        for (int i = 0; i < 12 && (i < 3 || stats().wantsFrame.load() || stats().segments().empty()); ++i)
            EXPECT_TRUE(render()); // the first frames of the fixture draw nothing yet
        EXPECT_FALSE(stats().holding.load());
        EXPECT_EQ(stats().liveDrawFromMs.load(), cutoff) << " slots=" << stats().slotCount.load();
        return scene->image.convertToFormat(QImage::Format_RGBA8888);
    };
    {
        frame().view = {double(E - 20 * tf), double(E + 5 * tf), 105'200.7, 105'600.7};
        show(tf, {tile - 1, tile}, E, L, open, 25'000, 1);
        ASSERT_TRUE(render(4)); // the fixture's first frames
    }
    for (const double pxPerColumn : {0.45, 0.6, 0.85, 1.2, 1.7})
        for (int phase = 0; phase < 8; ++phase) {
            SCOPED_TRACE("px/column=" + std::to_string(pxPerColumn) + " phase=" + std::to_string(phase));
            const double columns = double(scene->image.width()) / pxPerColumn;
            const double lo = double(E) - (std::floor(columns * 0.8) + phase / 8.0 + 0.03) * double(tf);
            const double hi = lo + columns * double(tf);
            const QImage seam = picture(E, lo, hi);
            const QImage ref = picture(E + tf, lo, hi);
            int worst = 0, worstX = -1, worstY = -1;
            for (int y = 0; y < seam.height(); ++y)
                for (int x = 0; x < seam.width(); ++x) {
                    const QColor a = seam.pixelColor(x, y), b = ref.pixelColor(x, y);
                    const int d = std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                                            std::abs(a.blue() - b.blue()), std::abs(a.alpha() - b.alpha())});
                    if (d > worst) { worst = d; worstX = x; worstY = y; }
                }
            EXPECT_LE(worst, 2) << "pixel (" << worstX << ", " << worstY << "), E at x="
                                << (double(E) - lo) / (hi - lo) * seam.width();
            EXPECT_EQ(stats().errors.load(), 0u);
        }
}

// The label words (HeatmapCellQuery's oracle on the
// drawn picture: the same SpanSet, live snapshot, timeframe and tick) equal the
// cells the node draws, read back from the GPU, for every bucket of the current
// picture: span bins with the fine source's fill pass, the live bin with its
// forming bucket, the current picture during a crossfade, and a picture held
// across a timeframe switch (labels follow the drawn picture, not the target).
struct LabelParity {
    size_t cells = 0, liveCells = 0, valid = 0, mismatches = 0;
    std::string first;
};
LabelParity compareLabels(const LabelCells &labels, const HeatmapCellCapture &capture, const std::vector<Segment> &segments,
                          int64_t tf) {
    LabelParity out;
    const auto &k = labels.key;
    for (const auto &segment : segments) {
        if (segment.kind == Segment::Loading) continue;
        for (int64_t b = ceilTo(segment.loMs, tf); b < segment.hiMs; b += tf) {
            const int64_t bucket = b / tf;
            if (bucket < k.firstBucket || bucket >= k.firstBucket + int64_t(k.columns)) continue;
            for (const auto &block : capture.blocks) {
                if (block.bin != segment.bin || bucket < block.grid.firstBucket ||
                    bucket >= block.grid.firstBucket + int64_t(block.grid.columns))
                    continue;
                const auto *gpu = reinterpret_cast<const uint32_t *>(block.result->data.constData());
                if (block.result->data.size() != qsizetype(uint64_t(block.grid.columns) * block.grid.rows * 4)) {
                    ++out.mismatches;
                    out.first = "readback size";
                    continue;
                }
                for (uint32_t r = 0; r < block.grid.rows; ++r) {
                    const int64_t bin = block.grid.firstBin + int64_t(block.grid.rows - 1 - r); // row 0 is the top
                    if (bin < k.firstBin || bin >= k.firstBin + int64_t(k.rows)) continue;
                    const uint32_t g = gpu[size_t(r) * block.grid.columns + size_t(bucket - block.grid.firstBucket)];
                    const uint32_t l = labels.cells[size_t(k.firstBin + k.rows - 1 - bin) * k.columns +
                                                    size_t(bucket - k.firstBucket)].word;
                    const bool bad = tiles::cellState(g) != tiles::cellState(l) ||
                                     (tiles::cellState(l) == tiles::kCellValid && (g & 0xffffu) != (l & 0xffffu));
                    if (bad && out.first.empty())
                        out.first = std::string(block.live ? "live" : "span") + " bucket " + std::to_string(bucket) +
                                    " bin " + std::to_string(bin) + " gpu " + std::to_string(g) + " label " + std::to_string(l);
                    out.mismatches += bad;
                    ++out.cells;
                    out.liveCells += block.live;
                    out.valid += tiles::cellState(l) == tiles::kCellValid;
                }
            }
        }
    }
    return out;
}

TEST_F(LiveNode, LabelWordsEqualTheDrawnBins) {
    const int64_t tf = minute, T = kEpoch + 2 * tiles::kTileColumns * tf;
    const int64_t E = T - 3 * minute, L = T - 6 * minute, open = T + minute;
    const int64_t viewLo = T - 24 * tf, viewHi = T + 8 * tf, liveEnd = ceilTo(open + minute, tf);
    const int64_t tileBefore = tiles::tileOfBucket(T / tf) - 1;
    frame().view.timeLoMs = double(viewLo);
    frame().view.timeHiMs = double(viewHi);
    auto labelsFor = [&](int64_t tick, const SpanSet &set, const LiveSnapshot *live) {
        LabelRequest q;
        q.serial = 1;
        q.tfMs = set.tfMs;
        q.tickUnits = tick;
        q.priceScale = 100;
        q.firstBucket = viewLo / set.tfMs;
        q.columns = uint32_t((liveEnd - viewLo) / set.tfMs);
        q.firstBin = int64_t(std::floor(frame().view.priceLo * 100 / double(tick)));
        q.rows = uint32_t(std::ceil(frame().view.priceHi * 100 / double(tick))) - uint32_t(q.firstBin);
        q.asset = "BTC";
        ChunkStore store;
        LabelWindowBuilder builder;
        auto out = builder.build(q, set, live, store, spans.held);
        EXPECT_TRUE(out->missing.empty());
        return out;
    };
    auto capture = [&] {
        frame().capture = std::make_shared<HeatmapCellCapture>();
        EXPECT_TRUE(render());
        auto out = frame().capture;
        frame().capture.reset();
        return out;
    };
    show(tf, {tileBefore, tileBefore + 1}, E, L, open, 25'000, 1);
    // $5 (the coarse source draws, the fine one fills its veil) and $1.
    for (const int64_t tick : {500, 100}) {
        SCOPED_TRACE("tick " + std::to_string(tick));
        frame().tickUnits = tick;
        frame().crossfadeMs = 0;
        ASSERT_TRUE(render(3));
        const auto cap = capture();
        const auto parity = compareLabels(*labelsFor(tick, *frame().spans, frame().live.get()), *cap, layer0(stats()), tf);
        EXPECT_EQ(parity.mismatches, 0u) << parity.first;
        EXPECT_GT(parity.valid, 500u);
        EXPECT_GT(parity.liveCells, 0u) << "the live bin (forming bucket) is compared";
        EXPECT_GT(stats().fillPasses.load(), 0u);
    }
    // A crossfade: the current picture (layer 0, the new tick) is what labels follow.
    frame().crossfadeMs = 5000;
    frame().tickUnits = 500;
    const auto fading = capture();
    ASSERT_TRUE(stats().crossfading.load());
    ASSERT_EQ(stats().drawnTickUnits.load(), 500);
    auto parity = compareLabels(*labelsFor(500, *frame().spans, frame().live.get()), *fading, layer0(stats()), tf);
    EXPECT_EQ(parity.mismatches, 0u) << parity.first;
    EXPECT_GT(parity.valid, 500u);
    frame().crossfadeMs = 0;
    ASSERT_TRUE(render(2));
    // A hold across a timeframe switch: the 5m spans cannot upload (no budget), so
    // the 1m picture stays drawn; labels of the drawn (1m) picture equal it.
    const auto drawnSet = frame().spans;
    const auto drawnLive = frame().live;
    frame().uploadBudgetBytes = 1;
    show(5 * minute, {tiles::tileOfBucket(T / (5 * minute)) - 1, tiles::tileOfBucket(T / (5 * minute))}, E,
         L / (5 * minute) * (5 * minute), open, 25'000, 2);
    frame().live.reset(); // the 5m live window is not uploaded either
    const auto held = capture();
    ASSERT_TRUE(stats().holding.load());
    ASSERT_EQ(stats().drawnTfMs.load(), tf);
    parity = compareLabels(*labelsFor(500, *drawnSet, drawnLive.get()), *held, layer0(stats()), tf);
    EXPECT_EQ(parity.mismatches, 0u) << parity.first;
    EXPECT_GT(parity.valid, 500u);
    EXPECT_EQ(stats().errors.load(), 0u);
}

// labels must describe the picture on screen. A new live version
// pages in over several frames (a small upload budget) while the node keeps
// drawing the previous one, and then a span revision (a later complete end) does
// the same through slot fallback. Each frame, as the chart does, the matched
// columns are computed BEFORE the frame (from the last frame's drawn segments and
// this frame's target); after it, every matched column's label words equal the
// cells the node drew in that frame, through every handover frame.
TEST_F(LiveNode, MatchedLabelColumnsEqualTheDrawnCellsThroughHandovers) {
    const int64_t tf = minute, T = kEpoch + 2 * tiles::kTileColumns * tf;
    const int64_t E = T - 3 * minute, L = T - 6 * minute, open = T + minute;
    const int64_t viewLo = T - 24 * tf, viewHi = T + 8 * tf;
    const int64_t tileBefore = tiles::tileOfBucket(T / tf) - 1;
    frame().view.timeLoMs = double(viewLo);
    frame().view.timeHiMs = double(viewHi);
    frame().tickUnits = 500;
    frame().crossfadeMs = 0;
    auto labelsFor = [&](const SpanSet &set, const LiveSnapshot *live) {
        LabelRequest q;
        q.serial = 1;
        q.tfMs = tf;
        q.tickUnits = 500;
        q.priceScale = 100;
        q.firstBucket = viewLo / tf;
        q.columns = uint32_t((viewHi + 4 * tf - viewLo) / tf);
        q.firstBin = int64_t(std::floor(frame().view.priceLo / 5));
        q.rows = uint32_t(std::ceil(frame().view.priceHi / 5)) - uint32_t(q.firstBin);
        q.liveVersion = live ? live->version : 0;
        ChunkStore store;
        LabelWindowBuilder builder;
        return builder.build(q, set, live, store, spans.held);
    };
    show(tf, {tileBefore, tileBefore + 1}, E, L, open, 25'000, 1);
    ASSERT_TRUE(render(3));
    std::vector<std::shared_ptr<const LabelCells>> labels{labelsFor(*frame().spans, frame().live.get())};
    std::vector<Segment> drawn;
    std::vector<uint8_t> ok;
    size_t compared = 0, liveCompared = 0, mismatches = 0, framesOnOldLive = 0, framesOnFallback = 0;
    std::string first;
    // One frame as the chart draws it: match first, then render and compare.
    auto frameAndCompare = [&] {
        const auto liveDraw = stats().copySegments(drawn);
        std::vector<std::vector<uint8_t>> masks;
        for (const auto &l : labels) {
            matchLabelColumns(*l, drawn, frame().spans.get(), frame().live.get(), ok, liveDraw);
            masks.push_back(ok);
        }
        frame().capture = std::make_shared<HeatmapCellCapture>();
        EXPECT_TRUE(render());
        const auto capture = frame().capture;
        frame().capture.reset();
        const auto segments = layer0(stats());
        for (size_t i = 0; i < labels.size(); ++i) {
            const auto &k = labels[i]->key;
            for (uint32_t x = 0; x < k.columns; ++x) {
                if (!masks[i][x]) continue;
                // The cells drawn for that bucket this frame.
                const int64_t bucket = k.firstBucket + x;
                const Segment *seg = nullptr;
                for (const auto &sg : segments)
                    if (sg.kind != Segment::Loading && sg.loMs <= bucket * tf && bucket * tf < sg.hiMs) seg = &sg;
                if (!seg) { ++mismatches; if (first.empty()) first = "matched column not drawn"; continue; }
                for (const auto &block : capture->blocks) {
                    if (block.bin != seg->bin || bucket < block.grid.firstBucket ||
                        bucket >= block.grid.firstBucket + int64_t(block.grid.columns))
                        continue;
                    const auto *gpu = reinterpret_cast<const uint32_t *>(block.result->data.constData());
                    for (uint32_t r = 0; r < block.grid.rows; ++r) {
                        const int64_t bin = block.grid.firstBin + int64_t(block.grid.rows - 1 - r);
                        if (bin < k.firstBin || bin >= k.firstBin + int64_t(k.rows)) continue;
                        const uint32_t g = gpu[size_t(r) * block.grid.columns + size_t(bucket - block.grid.firstBucket)];
                        const uint32_t w = labels[i]->cells[size_t(k.firstBin + k.rows - 1 - bin) * k.columns + x].word;
                        const bool bad = tiles::cellState(g) != tiles::cellState(w) ||
                                         (tiles::cellState(w) == tiles::kCellValid && (g & 0xffffu) != (w & 0xffffu));
                        if (bad && first.empty())
                            first = "labels v" + std::to_string(k.liveVersion) + " bucket " + std::to_string(bucket) +
                                    (block.live ? " live" : " span") + " bin " + std::to_string(bin);
                        mismatches += bad;
                        ++compared;
                        liveCompared += block.live;
                    }
                }
            }
        }
    };
    // 1. A new live version: the open minute completes and the next one opens.
    frame().uploadBudgetBytes = 2048;
    frame().live = spans.live(tf, L, open + minute, 25'000, 2);
    labels.push_back(labelsFor(*frame().spans, frame().live.get()));
    for (int i = 0; i < 3000 && (stats().liveVersion.load() != 2 || i < 3); ++i) {
        frameAndCompare();
        framesOnOldLive += stats().liveVersion.load() == 1;
    }
    frameAndCompare(); // one more frame on the new version
    ASSERT_EQ(stats().liveVersion.load(), 2u) << "the new live version paged in";
    EXPECT_GT(framesOnOldLive, 0u) << "the node drew the old version while the new one paged in";
    // Labels of the new version match the live columns now; the old ones never do.
    stats().copySegments(drawn);
    EXPECT_GT(matchLabelColumns(*labels[1], drawn, frame().spans.get(), frame().live.get(), ok), 0u);
    size_t liveMatched = 0;
    for (uint32_t x = 0; x < labels[1]->key.columns; ++x) liveMatched += ok[x] && labels[1]->liveColumns[x];
    EXPECT_GT(liveMatched, 0u);
    matchLabelColumns(*labels[0], drawn, frame().spans.get(), frame().live.get(), ok);
    for (uint32_t x = 0; x < labels[0]->key.columns; ++x) EXPECT_FALSE(ok[x] && labels[0]->liveColumns[x]);
    // 2. A span revision: both tiles are rebuilt through a later complete end with
    //    new values (new generations). They upload in small steps: slot fallback
    //    (the previous values) meanwhile.
    labels.clear();
    labels.push_back(labelsFor(*frame().spans, frame().live.get())); // the picture drawn now
    spans.rec.revision = 2;
    show(tf, {tileBefore, tileBefore + 1}, E + 2 * minute, L, open + minute, 25'000, 3);
    labels.push_back(labelsFor(*frame().spans, frame().live.get()));  // the revision's
    frame().uploadBudgetBytes = 16384;
    for (int i = 0; i < 3000 && (stats().fallbackSlots.load() > 0 || i < 3); ++i) {
        frameAndCompare();
        framesOnFallback += stats().fallbackSlots.load() > 0;
    }
    frameAndCompare();
    EXPECT_GT(framesOnFallback, 0u) << "the revision drew its previous content (slot fallback) first";
    EXPECT_EQ(stats().fallbackSlots.load(), 0u);
    stats().copySegments(drawn);
    EXPECT_GT(matchLabelColumns(*labels[1], drawn, frame().spans.get(), frame().live.get(), ok), 20u);
    // 3. The same live version, a revised span (new values) whose complete end
    //    moves INTO the drawn live window: when it is ready the node draws those
    //    buckets from the span, not from the unchanged live bin.
    const auto liveBefore = frame().live;
    const uint64_t liveVersion = stats().liveVersion.load();
    labels.clear();
    labels.push_back(labelsFor(*frame().spans, frame().live.get()));
    spans.rec.revision = 3;
    {
        std::vector<FakeSpans::Span> list;
        for (const int64_t t : {tileBefore, tileBefore + 1}) list.push_back(spans.span(tf, t, T + minute));
        frame().spans = spans.fake.set(tf, std::move(list)); // the live snapshot stays
    }
    labels.push_back(labelsFor(*frame().spans, frame().live.get()));
    size_t liveLabelColumnsNowSpan = 0;
    for (uint32_t x = 0; x < labels[0]->key.columns; ++x)
        liveLabelColumnsNowSpan += labels[0]->liveColumns[x] && !labels[1]->liveColumns[x];
    ASSERT_GT(liveLabelColumnsNowSpan, 0u) << "the revision takes buckets from the live window";
    framesOnFallback = 0;
    for (int i = 0; i < 3000 && (stats().fallbackSlots.load() > 0 || i < 3); ++i) {
        frameAndCompare();
        framesOnFallback += stats().fallbackSlots.load() > 0;
    }
    frameAndCompare();
    EXPECT_GT(framesOnFallback, 0u);
    EXPECT_EQ(frame().live, liveBefore);
    EXPECT_EQ(stats().liveVersion.load(), liveVersion) << "the live version never changed";
    EXPECT_EQ(mismatches, 0u) << first;
    EXPECT_GT(compared, 5000u);
    EXPECT_GT(liveCompared, 0u);
    EXPECT_EQ(stats().errors.load(), 0u);
}

// Four closed buckets across a tile boundary, followed by the forming minute.
// Keep each synthetic publication so the oracle can identify the one that
// actually drew, including an intermediate upload that was never the target
// of this frame.
class ClosedLiveLabels : public LiveNode {
protected:
    using Live = std::shared_ptr<const LiveSnapshot>;
    using Labels = std::shared_ptr<const LabelCells>;
    using Mask = std::vector<uint8_t>;
    const Mask closed{1, 1, 1, 1, 0}, exceptSecond{1, 0, 1, 1, 0}, all{1, 1, 1, 1, 1}, none{0, 0, 0, 0, 0};
    static constexpr int64_t edge = kEpoch + 2 * kTileMs, start = edge - 3 * minute, open = edge + minute;
    static constexpr uint64_t fullBudget = 128ull << 20;
    std::shared_ptr<LiveLifetime> life = std::make_shared<LiveLifetime>();
    std::array<std::shared_ptr<LiveEpoch>, 2> epochs{std::make_shared<LiveEpoch>(), std::make_shared<LiveEpoch>()};
    std::vector<Live> versions{nullptr};

    void history(int64_t through) {
        const auto tile = tiles::tileOfBucket(start / minute);
        auto set = std::make_shared<SpanSet>(*spans.fake.set(minute, {spans.span(minute, tile, through),
                                                                    spans.span(minute, tile + 1, through)}));
        set->serial = 1;
        frame().spans = set;
    }
    enum Edit { Forming, CorrectDeep, CorrectNear, OmitNear, OmitBoth, CarryNear, Rollover };
    Live publish(Edit edit = Forming) {
        const uint64_t version = versions.size(), observed = 12'000 + version * 400;
        const auto forming = open + (edit == Rollover ? minute : 0);
        auto next = std::make_shared<LiveSnapshot>(*spans.live(minute, start, forming, observed, version));
        for (size_t i = 0; i < next->sources.size(); ++i) {
            auto &source = next->sources[i];
            source.epoch = epochs.at(i);
            const bool isFine = source.source == kFine;
            if (edit == CarryNear && isFine) {
                source = versions.back()->sources.at(i);
                source.carried = true;
                continue;
            }
            auto data = std::make_shared<SparseColumns>(*source.columns);
            if ((edit == CorrectDeep && !isFine) || (edit == CorrectNear && isFine)) {
                auto correction = spans.rec;
                correction.revision = 5;
                data->columns.at(1) = correction.composed(source.source, minute, start, forming, observed).columns.at(1);
            }
            if (edit == OmitBoth || (edit == OmitNear && isFine)) {
                data->columns.erase(data->columns.begin() + 1);
                data->scannedRanges = {{start, start + minute}, {start + 2 * minute, data->endMs}};
            }
            for (auto &column : data->columns) column.flags |= recording::kProvisional;
            validate(*data);
            source.columns = data;
            source.gpu = std::make_shared<GpuSource>(buildGpuSource(*data));
        }
        next->continuity = closedContinuity(*next, {life, version}, versions.back().get());
        versions.push_back(next);
        return next;
    }
    Labels labels(const Live &live, bool rawNow = false) {
        LabelRequest q;
        q.serial = 12; // independent label request sequence
        q.spanVersion = frame().spans->version;
        q.liveVersion = live->version;
        q.tfMs = minute;
        q.tickUnits = frame().tickUnits;
        q.firstBucket = start / minute;
        q.columns = 5;
        q.rawNow = rawNow;
        const auto tick = q.tickUnits / q.priceScale;
        q.firstBin = int64_t(frame().view.priceLo / tick);
        q.rows = uint32_t(frame().view.priceHi / tick) - uint32_t(q.firstBin);
        ChunkStore store;
        LabelWindowBuilder builder;
        return builder.build(q, *frame().spans, live.get(), store, spans.held);
    }
    HeatmapTileStats::LiveDraw state() {
        std::vector<Segment> drawn;
        return stats().copySegments(drawn);
    }
    void SetUp() override {
        LiveNode::SetUp();
        if (HasFatalFailure() || IsSkipped()) return;
        spans.rec.shape.coarseGaps = false;
        spans.fake.availableEndMs = open + 2 * minute;
        frame().tfMs = minute;
        frame().view.timeLoMs = double(start - 8 * minute);
        frame().view.timeHiMs = double(open + 4 * minute);
        frame().uploadBudgetBytes = fullBudget;
        history(start);
        frame().live = publish();
        ASSERT_TRUE(render(4));
        ASSERT_EQ(state().drawn.version, 1u);
    }

    void compare(const LabelCells &labels, uint32_t x, const std::vector<Segment> &after,
                 const HeatmapCellCapture &capture) {
        const auto &q = labels.key;
        const auto bucket = q.firstBucket + x;
        SCOPED_TRACE(bucket);
        const Segment *owner = nullptr;
        for (const auto &s : after) if (s.loMs <= bucket * minute && s.hiMs >= (bucket + 1) * minute) {
            ASSERT_EQ(owner, nullptr) << "overlapping draws";
            owner = &s;
        }
        ASSERT_NE(owner, nullptr);
        ASSERT_EQ(owner->kind, Segment::Live);
        ASSERT_NE(owner->bin, 0u);
        ASSERT_GT(owner->liveVersion, 0u);
        ASSERT_LT(owner->liveVersion, versions.size());
        const auto tick = q.tickUnits / q.priceScale;
        std::vector<BinCell> expected(q.rows);
        for (const auto &source : versions[owner->liveVersion]->sources) {
            const auto &columns = source.columns->columns;
            const auto it = std::find_if(columns.begin(), columns.end(),
                                         [&](const auto &c) { return c.bucketStartMs == bucket * minute; });
            ASSERT_NE(it, columns.end());
            const auto pass = binColumn(*it, q.firstBin * tick, (q.firstBin + q.rows) * tick, tick, q.outputScale);
            ASSERT_EQ(pass.size(), q.rows);
            for (size_t y = 0; y < q.rows; ++y) if (!expected[y].valid) expected[y] = pass[y];
        }
        std::vector<unsigned> seen(q.rows);
        unsigned positive = 0;
        for (const auto &block : capture.blocks) {
            const auto &grid = block.grid;
            if (block.bin != owner->bin || bucket < grid.firstBucket || bucket >= grid.firstBucket + grid.columns)
                continue;
            ASSERT_TRUE(block.live && block.result);
            ASSERT_EQ(grid.displayTick, tick);
            const auto &bytes = block.result->data;
            ASSERT_EQ(bytes.size(), qsizetype(uint64_t(grid.columns) * grid.rows * sizeof(uint32_t)));
            const auto *gpu = reinterpret_cast<const uint32_t *>(bytes.constData());
            for (uint32_t r = 0; r < grid.rows; ++r) {
                const auto bin = grid.firstBin + int64_t(grid.rows - 1 - r);
                if (bin < q.firstBin || bin >= q.firstBin + q.rows) continue;
                const auto y = size_t(q.firstBin + q.rows - 1 - bin);
                ++seen[y];
                const auto word = gpu[size_t(r) * grid.columns + size_t(bucket - grid.firstBucket)];
                const auto &cell = labels.cells.at(y * q.columns + x);
                const auto &truth = expected[y];
                ASSERT_EQ(tiles::cellState(word), tiles::cellState(cell.word)) << bin;
                ASSERT_EQ(truth.valid, tiles::cellState(word) == tiles::kCellValid) << bin;
                if (!truth.valid) continue;
                ASSERT_EQ(word & 0xffffu, truth.code) << bin;
                EXPECT_EQ(word & 0xffffu, cell.word & 0xffffu) << bin;
                LabelCell text;
                text.value = truth.dominantAsk ? truth.ask : truth.bid;
                ASSERT_EQ(cell.value, text.value) << bin;
                positive += text.value > 0;
                formatLabelCell(text, (bin + 0.5) * tick);
                for (int f = 0; f < chart::kNumberForms; ++f) {
                    ASSERT_STREQ(cell.usd[f], text.usd[f]) << bin;
                    ASSERT_STREQ(cell.asset[f], text.asset[f]) << bin;
                }
            }
        }
        EXPECT_EQ(seen, std::vector<unsigned>(q.rows, 1));
        EXPECT_GT(positive, 0u);
    }
    void draw(const Live &target, const Labels &worker, const Mask &expected) {
        frame().live = target;
        std::vector<Segment> drawn;
        const auto before = stats().copySegments(drawn);
        SCOPED_TRACE(testing::Message() << "drawn " << before.drawn.version << " pending " << before.pending.version
                                      << " worker " << worker->key.liveVersion << " target " << target->version);
        Mask matched;
        matchLabelColumns(*worker, drawn, frame().spans.get(), target.get(), matched, before);
        EXPECT_EQ(matched, expected);

        frame().capture = std::make_shared<HeatmapCellCapture>();
        ASSERT_TRUE(render());
        const auto capture = frame().capture;
        frame().capture.reset();
        const auto after = layer0(stats());
        for (uint32_t x = 0; x < matched.size(); ++x) {
            if (matched[x] && worker->liveColumns[x]) {
                ASSERT_NO_FATAL_FAILURE(compare(*worker, x, after, *capture));
            }
        }
        EXPECT_EQ(stats().errors.load(), 0u);
        EXPECT_EQ(stats().missingDraws.load(), 0u);
        EXPECT_EQ(stats().unpinnedDraws.load(), 0u);
    }
};

TEST_F(ClosedLiveLabels, CorrectionsAndOmissionsSuppressOnlyTheirOwnBucket) {
    const auto old = labels(versions[1]);
    const auto correction = publish(CorrectDeep);
    draw(correction, old, exceptSecond); // the correction can draw in this very frame
    ASSERT_EQ(stats().liveVersion.load(), correction->version);
    draw(correction, labels(correction), all);
    const auto back = publish();
    draw(back, old, exceptSecond);
    draw(back, old, exceptSecond); // drawn and target are A again, but labels predate B
    const auto restored = labels(back);
    draw(back, restored, all);
    publish(CorrectDeep); // B was published but the node never saw it
    const auto afterSkip = publish();
    draw(afterSkip, restored, exceptSecond);

    const auto hole = publish(OmitBoth);
    draw(hole, labels(afterSkip), exceptSecond);
    const auto missing = labels(hole);
    ASSERT_EQ(missing->columnStates.at(1), BucketState::NotLoaded);
    for (uint32_t y = 0; y < missing->key.rows; ++y)
        ASSERT_EQ(tiles::cellState(missing->cells.at(y * missing->key.columns + 1).word), tiles::kCellLoading);
    const auto full = publish();
    draw(full, missing, exceptSecond);
    const auto normal = labels(full);
    draw(full, normal, all);

    // At $5 the deep pass wins. A hidden correction or omission in the
    // other source still revokes just this bucket.
    const auto hidden = publish(CorrectNear);
    const auto revised = labels(hidden);
    for (uint32_t y = 0; y < normal->key.rows; ++y) {
        const auto index = y * normal->key.columns + 1;
        ASSERT_EQ(normal->cells[index].value, revised->cells[index].value);
    }
    draw(hidden, normal, exceptSecond);
    draw(publish(OmitNear), revised, exceptSecond);
}

TEST_F(ClosedLiveLabels, PendingUploadsAndSkippedTargetsRespectEveryIntermediatePublication) {
    const auto original = labels(versions[1]);
    const auto pending = publish();
    frame().uploadBudgetBytes = 2048;
    draw(pending, original, closed);
    ASSERT_TRUE(state().hasPending);
    ASSERT_EQ(state().pending.version, pending->version);
    const auto skipped = publish();
    const auto newer = publish();
    const auto latest = labels(newer);
    auto page = [&](const Live &target, const Live &intermediate, const Labels &worker, const Mask &expected) {
        frame().uploadBudgetBytes = 8192;
        bool sawIntermediate = false;
        for (int i = 0; i < 256 && stats().liveVersion.load() != target->version; ++i) {
            draw(target, worker, expected);
            ASSERT_FALSE(HasFailure());
            ASSERT_NE(stats().liveVersion.load(), skipped->version);
            sawIntermediate |= stats().liveVersion.load() == intermediate->version;
        }
        EXPECT_TRUE(sawIntermediate);
        ASSERT_EQ(stats().liveVersion.load(), target->version);
        draw(target, labels(target), all);
    };
    ASSERT_NO_FATAL_FAILURE(page(newer, pending, latest, closed));

    // A newer pending correction can complete ahead of an older target.
    // Across A -> B -> A the intermediate B actually draws before A returns.
    const auto olderTarget = publish();
    const auto conflict = publish(CorrectDeep);
    frame().uploadBudgetBytes = 2048;
    draw(conflict, latest, exceptSecond);
    ASSERT_EQ(state().pending.version, conflict->version);
    draw(olderTarget, latest, none);
    ASSERT_TRUE(state().hasPending);
    const auto again = publish();
    ASSERT_NO_FATAL_FAILURE(page(again, conflict, labels(again), exceptSecond));
    draw(again, latest, exceptSecond);

    // With enough budget, both uploads can finish in one prepare.
    frame().uploadBudgetBytes = 2048;
    draw(publish(), labels(again), closed);
    ASSERT_TRUE(state().hasPending);
    const auto uploads = stats().liveUploads.load();
    frame().uploadBudgetBytes = fullBudget;
    const auto both = publish();
    draw(both, labels(again), closed);
    EXPECT_EQ(stats().liveUploads.load() - uploads, 2u);
    EXPECT_EQ(stats().liveVersion.load(), both->version);

    // The resident, worker and next target share a run. A separate pending
    // upload with no proof must still veto the match.
    const auto next = publish();
    const auto known = labels(both);
    frame().uploadBudgetBytes = 2048;
    draw(publish(CarryNear), known, none);
    ASSERT_TRUE(state().hasPending);
    ASSERT_EQ(state().pending.version, 0u);
    draw(next, known, none);
}

TEST_F(ClosedLiveLabels, HandoffAndRolloverRespectLiveOwnership) {
    const auto old = labels(versions[1], true);
    const auto next = publish();
    draw(next, old, closed);
    history(start + 2 * minute);
    frame().uploadBudgetBytes = 16'384;
    draw(next, old, {0, 0, 1, 1, 0});
    ASSERT_GT(stats().fallbackSlots.load(), 0u);
    frame().uploadBudgetBytes = fullBudget;
    draw(next, old, {0, 0, 1, 1, 0});
    ASSERT_EQ(stats().fallbackSlots.load(), 0u);
    const auto transferred = labels(next);
    EXPECT_EQ(transferred->liveColumns, (std::vector<bool>{false, false, true, true, true}));
    const auto rollover = publish(Rollover);
    draw(rollover, old, none);
    draw(rollover, labels(rollover), all);
}

TEST_F(ClosedLiveLabels, SplitSourceHandoff) {
    const auto old = labels(versions[1]);
    const auto next = publish();
    const auto tile = tiles::tileOfBucket(start / minute);
    auto split = spans.span(minute, tile, start);
    split.sources.at(1) = spans.build(minute, tile, kFine, start + minute);
    ASSERT_EQ(split.sources[0]->completeEndMs, start);
    ASSERT_EQ(split.sources[1]->completeEndMs, start + minute);
    auto mixed = std::make_shared<SpanSet>(*spans.fake.set(minute, {split, spans.span(minute, tile + 1, start)}));
    mixed->serial = next->serial;
    frame().spans = mixed;

    // The common cutoff still leaves the first bucket live. The fine source
    // alone reaches it, so only the other three closed buckets can keep labels.
    ASSERT_TRUE(labels(next)->liveColumns.at(0));
    draw(next, old, {0, 1, 1, 1, 0});
}

TEST_F(ClosedLiveLabels, TickChangeFadeAndHoldFenceTheDrawnEvidence) {
    frame().fadeNowForTest = std::chrono::steady_clock::time_point{};
    frame().crossfadeMs = 150;
    frame().tickUnits = 100;
    const auto next = publish();
    const auto fine = labels(next);
    draw(next, fine, none);
    ASSERT_TRUE(stats().crossfading.load());
    ASSERT_EQ(state().bin, 0u);
    const auto corrected = publish(CorrectNear);
    draw(corrected, fine, none);
    *frame().fadeNowForTest += std::chrono::milliseconds(250);
    draw(corrected, fine, none);
    ASSERT_FALSE(stats().crossfading.load());
    draw(corrected, fine, exceptSecond);
    draw(corrected, labels(corrected), all); // the $1 tick uses the fine pass

    frame().tfMs = 5 * minute;
    frame().spans = spans.fake.set(frame().tfMs, {});
    frame().live.reset();
    ASSERT_TRUE(render());
    ASSERT_TRUE(stats().holding.load());
    EXPECT_EQ(state().bin, 0u);
}

// The partial column (spec rule 5): the forming minute is the time-weighted
// average over the time covered so far. Rows covered for the whole observed time
// are observed (a row without an entry is a real zero, drawn as valid); rows
// covered for part of it draw the veil, never zero.
TEST_F(LiveNode, PartialColumnVeilsRowsNotCoveredForTheWholeObservedTime) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, open = T - 4 * minute;
    frame().tickUnits = 100; // $1: one native row of the fine source per cell
    frame().view = {double(T - 20 * minute), double(T), 99'950, 100'090};
    show(tf, {tiles::tileOfBucket(T / tf) - 1}, open, open, open, 20'000, 1);
    frame().capture = std::make_shared<HeatmapCellCapture>();
    ASSERT_TRUE(render(2));
    const auto capture = frame().capture;
    const auto segments = layer0(stats());
    const auto check = checkCells(spans.rec, *capture, segments, tf, T - 20 * minute, open, 20'000);
    EXPECT_EQ(check.mismatches, 0u) << check.first;
    ASSERT_EQ(check.liveBuckets, 1u) << "the forming minute is drawn by the live bin";
    // Read the forming column of the live bin: states by price.
    const HeatmapCellCapture::Block *live = nullptr;
    for (const auto &b : capture->blocks)
        if (b.live) live = &b;
    ASSERT_TRUE(live);
    const auto *cells = reinterpret_cast<const uint32_t *>(live->result->data.constData());
    const size_t column = size_t(open / tf - live->grid.firstBucket);
    uint32_t zeroBelow = 0, validBelow = 0, veilAbove = 0, validAbove = 0;
    for (uint32_t r = 0; r < live->grid.rows; ++r) {
        const double price = double(live->grid.firstBin + int64_t(live->grid.rows - 1 - r)) * live->grid.displayTick;
        if (price < 99'960 || price > 100'080) continue; // inside the fine band, inside the view
        const uint32_t cell = cells[size_t(r) * live->grid.columns + column];
        const auto state = tiles::cellState(cell);
        if (price + 1 <= spans.rec.partialFromPrice) {
            validBelow += state == tiles::kCellValid;
            zeroBelow += state == tiles::kCellValid && (cell & 0x7fffu) == 0;
        } else if (price >= spans.rec.partialFromPrice) {
            veilAbove += state == tiles::kCellVeil;
            validAbove += state == tiles::kCellValid;
        }
    }
    EXPECT_GT(validBelow, 50u) << "rows covered the whole observed time are drawn";
    EXPECT_GT(zeroBelow, 0u) << "a covered row without an entry is a real zero";
    EXPECT_GT(veilAbove, 20u) << "rows covered for part of the observed time veil";
    EXPECT_EQ(validAbove, 0u) << "never zero (or a value) where not observed the whole time";
}

// ---------------------------------------------------------------- rollover
// Minute rollover never blanks: a scripted sequence of fake-controller snapshots
// (forming minute grows, rolls over into the next minute and across a tile edge,
// the chunk commits and its rebuilt span uploads over several frames at a small
// budget, then L advances as the controller does after the upload report). In
// every frame the current picture draws data from the view start without a hole,
// its end never moves left, and every bucket is drawn exactly once.
TEST_F(LiveNode, RolloverSequenceNeverShrinksDrawnCoverage) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs; // tile edge
    const int64_t tile1 = tiles::tileOfBucket(T / tf) - 1, tile2 = tile1 + 1;
    const int64_t viewLo = T - 40 * minute;
    frame().view.timeLoMs = double(viewLo);
    frame().view.timeHiMs = double(T + 6 * minute);
    struct Step {
        std::vector<int64_t> tiles;
        int64_t cutoff, L, open;
        uint64_t observed;
        int frames;
        uint64_t budget;
    };
    const std::vector<Step> steps{
        {{tile1}, T - 2 * minute, T - 2 * minute, T - 2 * minute, 10'000, 3, 8u << 20},
        {{tile1}, T - 2 * minute, T - 2 * minute, T - 2 * minute, 40'000, 2, 8u << 20},
        {{tile1}, T - 2 * minute, T - 2 * minute, T - minute, 5'000, 2, 8u << 20},   // rollover: T-2 pending
        {{tile1}, T - minute, T - 2 * minute, T - minute, 15'000, 12, 64u << 10},    // commit: rebuilt span uploads slowly
        {{tile1}, T - minute, T - minute, T - minute, 30'000, 2, 8u << 20},          // upload reported: L advances
        {{tile1}, T - minute, T - minute, T, 3'000, 2, 8u << 20},                    // rollover across the tile edge
        {{tile1, tile2}, T, T - minute, T, 10'000, 12, 64u << 10},                   // commit; tile 2 appears
        {{tile1, tile2}, T, T, T, 20'000, 2, 8u << 20},                              // L advances
        {{tile1, tile2}, T, T, T + minute, 2'000, 3, 8u << 20},                      // the next rollover
    };
    uint64_t version = 0;
    int64_t lastEnd = 0;
    int frames = 0, fallbackFrames = 0;
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &s = steps[i];
        show(tf, s.tiles, s.cutoff, s.L, s.open, s.observed, ++version);
        frame().uploadBudgetBytes = s.budget;
        for (int f = 0; f < s.frames; ++f) {
            ASSERT_TRUE(render());
            ++frames;
            const auto segments = layer0(stats());
            const int64_t end = dataCoverageEnd(segments, viewLo);
            EXPECT_GE(end, lastEnd) << "step " << i << " frame " << f << ": drawn coverage shrank";
            EXPECT_GE(end, ceilTo(s.open + minute, tf)) << "step " << i << " frame " << f << ": the forming minute is drawn";
            const auto notOnce = bucketsNotOnce(segments, tf, viewLo, ceilTo(s.open + minute, tf));
            EXPECT_TRUE(notOnce.empty()) << "step " << i << " frame " << f << ": " << notOnce.size()
                                         << " buckets, first: " << (notOnce.empty() ? "" : notOnce[0]);
            for (const auto &seg : segments)
                EXPECT_FALSE(seg.kind == Segment::Loading && seg.loMs < end && seg.hiMs > viewLo)
                    << "step " << i << " frame " << f << ": loading inside the drawn data";
            lastEnd = std::max(lastEnd, end);
            fallbackFrames += stats().fallbackSlots.load() > 0;
        }
    }
    EXPECT_GT(frames, 35);
    EXPECT_GT(fallbackFrames, 4) << "the rebuilt span uploaded over several frames (its old bin drew meanwhile)";
    EXPECT_EQ(stats().missingDraws.load(), 0u);
    EXPECT_EQ(stats().errors.load(), 0u);
}

// L advances only after every source of the live-edge span reported its upload.
// Where the view does not overlap a finer source's band nothing bins
// it, so the node acknowledges it without an upload (no GPU memory); once the
// view moves into the band the released image is reported missing, so the
// controller rebuilds it. Elsewhere a finer source out of its band just waits.
TEST_F(LiveNode, LiveEdgeSpansAcknowledgeOutOfBandSourcesWithoutUploadingThem) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t open = T - 4 * minute;
    frame().view = {double(T - 3 * kTileMs), double(T), 103'000, 103'400}; // far above the fine band
    auto capacity = std::make_shared<HeatmapCapacity>();
    frame().capacity = capacity;
    spans.fake.availableEndMs = open + minute;
    frame().tfMs = tf;
    auto list = [&](bool released) {
        std::vector<FakeSpans::Span> out{spans.span(tf, tile1 - 2, open), spans.span(tf, tile1 - 1, open),
                                         spans.span(tf, tile1, open)};
        if (released) // the controller released the acknowledged image
            for (auto &b : out.back().sources) b = FakeSpans::released(b);
        return out;
    };
    frame().spans = spans.fake.set(tf, list(false));
    frame().live = spans.live(tf, open, open, 20'000, 1);
    ASSERT_TRUE(render(3));
    std::set<std::pair<int64_t, std::string>> uploaded;
    for (const auto &key : capacity->take().uploaded) uploaded.emplace(key.span.tile, key.source);
    EXPECT_TRUE(uploaded.contains({tile1, kFine})) << "the live-edge span's fine source is acknowledged";
    EXPECT_TRUE(uploaded.contains({tile1, kCoarse}));
    EXPECT_FALSE(uploaded.contains({tile1 - 2, kFine})) << "away from the live edge only wanted sources report";
    EXPECT_TRUE(uploaded.contains({tile1 - 2, kCoarse}));
    EXPECT_EQ(stats().acknowledgedOnly.load(), 1u);
    EXPECT_EQ(stats().residentSources.load(), 3u) << "the acknowledged source takes no GPU memory";
    // The live bin bins both sources (one fill pass per bin); span bins only the coarse one.
    EXPECT_EQ(stats().fillPasses.load(), stats().liveBinPasses.load() / 2) << "out of its band, no span fill pass";
    // The controller released both images (it was told both are uploaded); the
    // node holds the coarse one, and reports nothing missing while out of band.
    frame().spans = spans.fake.set(tf, list(true));
    ASSERT_TRUE(render(3));
    capacity->take();
    EXPECT_EQ(stats().missingReports.load(), 0u) << "out of band, the acknowledged source is not missing";
    // Into the fine band: the acknowledged source is now wanted and reported missing (rebuild).
    frame().view.priceLo = 99'800;
    frame().view.priceHi = 100'200;
    ASSERT_TRUE(render(2));
    std::set<std::pair<int64_t, std::string>> missing;
    for (const auto &key : capacity->take().missing) missing.emplace(key.span.tile, key.source);
    EXPECT_TRUE(missing.contains({tile1, kFine})) << "wanted now: the controller must rebuild it";
    EXPECT_FALSE(missing.contains({tile1, kCoarse})) << "the coarse source is held";
}

// A live replacement pages in within the frame's upload budget
// (shared with span sources) and the previous live picture keeps drawing until
// all of its sources are resident. A 45-minute bridge (about 1 MB over two
// sources) at a 64 KiB budget takes many frames, none above the budget.
TEST_F(LiveNode, LiveUploadsStayWithinTheFrameBudgetWhileThePreviousVersionDraws) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t cutoff = T - 50 * minute;
    frame().view = {double(T - 60 * minute), double(T), 99'800, 100'200};
    show(tf, {tile1 - 1, tile1}, cutoff, cutoff, cutoff, 20'000, 1);
    ASSERT_TRUE(render(3));
    ASSERT_EQ(stats().liveVersion.load(), 1u);
    constexpr uint64_t budget = 64u << 10;
    frame().uploadBudgetBytes = budget;
    const uint64_t uploadedBefore = stats().liveUploadBytes.load();
    show(tf, {tile1 - 1, tile1}, cutoff, cutoff, cutoff + 45 * minute, 30'000, 2);
    uint64_t imageBytes = 0;
    for (const auto &source : frame().live->sources) imageBytes += source.gpu->bytes();
    ASSERT_GT(imageBytes, 8 * budget);
    int frames = 0, oldFrames = 0;
    uint64_t maxFrame = 0;
    while (stats().liveVersion.load() != 2 && frames < 200) {
        ASSERT_TRUE(render());
        ++frames;
        maxFrame = std::max<uint64_t>(maxFrame, stats().frameUploadBytes.load());
        if (stats().liveVersion.load() == 1) {
            ++oldFrames;
            bool live = false;
            for (const auto &seg : layer0(stats())) live = live || (seg.kind == Segment::Live && seg.liveVersion == 1);
            EXPECT_TRUE(live) << "frame " << frames << ": the previous live picture keeps drawing";
        }
    }
    EXPECT_EQ(stats().liveVersion.load(), 2u) << "the replacement completed";
    EXPECT_LE(maxFrame, budget) << "no frame records more than its upload budget";
    EXPECT_GE(oldFrames, int(imageBytes / budget) - 1) << "it paged in over many frames";
    EXPECT_EQ(stats().liveUploadBytes.load() - uploadedBefore, imageBytes);
    EXPECT_EQ(stats().errors.load(), 0u);
}

// Live residency follows GPU pressure. A long bridge (L lagging)
// grows the live buffer sets; once the window is small again and the node is
// over a tight cap, the oversized spare goes and the next refill right-sizes the
// set it reuses, so resident bytes come back under the cap and the capacity
// report shows free bytes again.
TEST_F(LiveNode, LiveCapacityRecoversAfterALargeWindowShrinksUnderATightCap) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t cutoff = T - 55 * minute;
    frame().view = {double(T - 60 * minute), double(T), 99'800, 100'200};
    auto capacity = std::make_shared<HeatmapCapacity>();
    frame().capacity = capacity;
    uint64_t version = 0;
    auto small = [&](int n) {
        for (int i = 0; i < n; ++i) {
            show(tf, {tile1 - 1, tile1}, T - 2 * minute, T - 2 * minute, T - 2 * minute, 5'000 + 4'000 * i, ++version);
            ASSERT_TRUE(render(2));
        }
    };
    small(6);
    const uint64_t baseline = stats().residentBytes.load();
    for (int i = 0; i < 3; ++i) { // a 53-minute bridge
        show(tf, {tile1 - 1, tile1}, cutoff, cutoff, T - 2 * minute, 10'000 + 5'000 * i, ++version);
        ASSERT_TRUE(render(2));
    }
    const uint64_t peak = stats().residentBytes.load();
    ASSERT_GT(peak, baseline + (512u << 10)) << "the bridge grew the live sets";
    const uint64_t cap = baseline + (peak - baseline) / 4;
    frame().gpuCapBytes = cap;
    small(6);
    EXPECT_LE(stats().residentBytes.load(), cap) << "resident " << stats().residentBytes.load() << " baseline "
                                                 << baseline << " peak " << peak;
    const auto report = capacity->take();
    EXPECT_GT(report.freeBytes, 0u) << "capacity recovered";
    EXPECT_EQ(stats().liveVersion.load(), version);
    EXPECT_EQ(stats().errors.load(), 0u);
}

// A -> B -> A -> C before the fades end, with a new live version
// after the first A: every picture keeps its own live content at its own
// opacity. The first A picture still shows version 1 (the second A got a live
// bin of its own instead of re-binning the one a fading layer draws).
TEST_F(LiveNode, ReturningToATickNeverMutatesALiveBinAFadingPictureDraws) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t open = T - 5 * minute;
    frame().view = {double(T - 30 * minute), double(T), 99'800, 100'200};
    frame().crossfadeMs = 60'000;
    // Fixed instants make every fade opacity independent of GPU and CPU scheduling.
    auto fadeNow = std::chrono::steady_clock::time_point{std::chrono::seconds{1}};
    frame().fadeNowForTest = fadeNow;
    show(tf, {tile1}, open, open, open, 10'000, 1);
    frame().tickUnits = 500; // A
    ASSERT_TRUE(render(3));
    frame().fadeNowForTest = fadeNow += std::chrono::milliseconds{100};
    frame().tickUnits = 1000; // B
    ASSERT_TRUE(render());
    frame().live = spans.live(tf, open, open, 25'000, 2); // a new version while A fades
    ASSERT_TRUE(render());
    frame().fadeNowForTest = fadeNow += std::chrono::milliseconds{100};
    frame().tickUnits = 500; // A again
    ASSERT_TRUE(render());
    frame().fadeNowForTest = fadeNow += std::chrono::milliseconds{100};
    frame().tickUnits = 2000; // C
    ASSERT_TRUE(render());
    frame().fadeNowForTest = fadeNow += std::chrono::milliseconds{30};
    ASSERT_TRUE(render());
    std::map<uint8_t, Segment> live;
    for (const auto &seg : stats().segments())
        if (seg.kind == Segment::Live) live[seg.layer] = seg;
    ASSERT_EQ(live.size(), 4u) << "the current picture and three fading pictures each draw a live bin";
    EXPECT_EQ(live[1].liveVersion, 1u) << "the first A picture keeps the content it faded out with";
    EXPECT_EQ(live[3].liveVersion, 2u) << "the second A picture";
    EXPECT_NE(live[1].bin, live[3].bin);
    EXPECT_EQ(live[0].opacity, 1.0f);
    EXPECT_FLOAT_EQ(live[1].opacity, float(1 - 230.0 / 60'000));
    EXPECT_FLOAT_EQ(live[2].opacity, float(1 - 130.0 / 60'000));
    EXPECT_FLOAT_EQ(live[3].opacity, float(1 - 30.0 / 60'000));
    EXPECT_LT(live[1].opacity, live[2].opacity) << "older layers fade further";
    EXPECT_LT(live[2].opacity, live[3].opacity);
    EXPECT_LT(live[3].opacity, 1.0f);
    EXPECT_EQ(stats().missingDraws.load(), 0u);
    EXPECT_EQ(stats().unpinnedDraws.load(), 0u);
}

// ---------------------------------------------------------------- transitions
// The live bin is an ordinary drawn entry: on a tick change the old tick's live
// bin fades with its layer while the new tick bins the live window in the same
// frame (new versions keep arriving during the fade); on a timeframe switch the
// held picture keeps the old timeframe's live bin until the new spans are ready.
// Every drawn bin stays resident with its sources. Without the retention rules
// (the node then frees what the target does not use) the same scenario draws
// content that is gone.
struct RetentionRun {
    uint64_t framesDrawnNotResident = 0, fadingLiveFrames = 0, heldLiveFrames = 0, sameFrameLiveTick = 0;
    // With Frame::extendLive: frames that extended before the switch; held frames that
    // extended (by stats or by any lit pixel right of the held live end); and whether the
    // extension came back once the 5m replacement became current.
    uint64_t extendedBeforeSwitch = 0, heldExtended = 0, heldExtensionPixels = 0;
    bool resumed = false;
};
RetentionRun runLiveRetention(Spans &spans, Scene &scene, bool extend = false) {
    RetentionRun r;
    auto &f = scene.host->frame;
    f.extendLive = extend;
    const auto &st = *scene.host->stats;
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t open = T - 5 * minute;
    f.view = {double(T - 30 * minute), double(T), 99'800, 100'200};
    f.tickUnits = 500;
    f.crossfadeMs = 60'000; // the fade outlasts the scenario
    uint64_t version = 0;
    auto show = [&](int64_t tfMs, std::vector<FakeSpans::Span> list, std::shared_ptr<const LiveSnapshot> live) {
        spans.fake.availableEndMs = open + minute;
        f.tfMs = tfMs;
        f.spans = spans.fake.set(tfMs, std::move(list));
        f.live = std::move(live);
    };
    auto check = [&] {
        if (!subset(st.drawnIds(), st.residentIds())) ++r.framesDrawnNotResident;
    };
    show(tf, {spans.span(tf, tile1, open)}, spans.live(tf, open, open, 10'000, ++version));
    for (int i = 0; i < 3; ++i) { scene.frame(); check(); }
    // Tick change: $5 -> $10. The $10 live bin is drawn in the same frame.
    f.tickUnits = 1000;
    scene.frame();
    check();
    for (const auto &s : st.segments()) {
        if (s.kind != Segment::Live) continue;
        if (s.layer == 0) ++r.sameFrameLiveTick;
        if (s.layer > 0) ++r.fadingLiveFrames;
    }
    for (int i = 0; i < 4; ++i) { // new versions during the fade
        f.live = spans.live(tf, open, open, 12'000 + 2'000 * i, ++version);
        scene.frame();
        check();
        for (const auto &s : st.segments()) r.fadingLiveFrames += s.kind == Segment::Live && s.layer > 0;
        r.extendedBeforeSwitch += st.extendFromMs.load() == open + minute;
    }
    // The held live end (T - 4 min) on the 480 px rect over [T - 30 min, T].
    const int heldEdge = int(std::ceil(double(open + minute - (T - 30 * minute)) / double(30 * minute) * 480.0));
    // Timeframe switch to 5m with nothing built yet: the 1m picture (with its live
    // bin) holds; the controller's live window is gone until it composes 5m.
    show(5 * minute, {}, nullptr);
    for (int i = 0; i < 4; ++i) {
        scene.frame();
        check();
        bool live = false;
        for (const auto &s : st.segments()) live = live || (s.kind == Segment::Live && s.layer == 0);
        r.heldLiveFrames += st.holding.load() && live;
        if (!st.holding.load()) continue;
        r.heldExtended += st.extendFromMs.load() != 0 || st.extendBucket.load() != -1;
        const QImage image = scene.image.convertToFormat(QImage::Format_RGBA8888);
        for (int y = 0; y < image.height(); ++y)
            for (int x = heldEdge + 1; x < image.width(); ++x) r.heldExtensionPixels += image.pixel(x, y) != qRgba(0, 0, 0, 255);
    }
    if (!extend) return r;
    // The 5m replacement arrives (its spans and live window): it becomes current and extends.
    const int64_t tf5 = 5 * minute, end5 = ceilTo(open + minute, tf5); // the 5m live end
    spans.fake.availableEndMs = end5; // 5m spans compose whole 5m buckets
    std::vector<FakeSpans::Span> five;
    for (int64_t t = tiles::tileOfBucket((T - 30 * minute) / tf5); t <= tiles::tileOfBucket((T - 1) / tf5); ++t)
        five.push_back(spans.span(tf5, t, open));
    f.tfMs = tf5;
    f.spans = spans.fake.set(tf5, std::move(five));
    f.live = spans.live(tf5, end5 - 2 * tf5, open, 20'000, ++version);
    for (int i = 0; i < 12 && !r.resumed; ++i) {
        scene.frame();
        check();
        r.resumed = !st.holding.load() && st.extendFromMs.load() == end5;
    }
    return r;
}
TEST_F(LiveNode, LiveBinIsRetainedThroughHeldAndFadingPictures) {
    {
        const auto r = runLiveRetention(spans, *scene);
        EXPECT_EQ(r.framesDrawnNotResident, 0u);
        EXPECT_EQ(r.sameFrameLiveTick, 1u) << "the new tick's live bin draws in the frame of the tick change";
        EXPECT_GE(r.fadingLiveFrames, 5u) << "the old tick's live bin fades with its layer";
        EXPECT_EQ(r.heldLiveFrames, 4u) << "the held picture keeps the old timeframe's live bin";
        EXPECT_EQ(stats().missingDraws.load(), 0u);
        EXPECT_EQ(stats().unpinnedDraws.load(), 0u) << "drawn live bins keep their buffer sets";
        EXPECT_EQ(stats().errors.load(), 0u);
    }
    HeatmapTileNode::setRetentionDisabledForTest(true);
    {
        Scene other;
        ASSERT_TRUE(other.create(QSize(480, 200))) << other.error.toStdString();
        other.host->frame.view = frame().view;
        const auto r = runLiveRetention(spans, other);
        EXPECT_GT(other.host->stats->missingDraws.load() + r.framesDrawnNotResident, 0u)
            << "without retention, the fading and held live bins are dropped";
    }
    HeatmapTileNode::setRetentionDisabledForTest(false);
}

// Held pictures never extend (review 2026-12-08): while a timeframe switch holds the old
// picture, its live bin draws but nothing is drawn right of it; the extension returns
// once the replacement is the current picture.
TEST_F(LiveNode, AHeldPictureDoesNotExtendAndTheReplacementDoes) {
    const auto r = runLiveRetention(spans, *scene, true);
    EXPECT_EQ(r.heldLiveFrames, 4u) << "the held picture still draws the old live bin";
    EXPECT_GT(r.extendedBeforeSwitch, 0u) << "the current picture extended before the switch";
    EXPECT_EQ(r.heldExtended, 0u) << "no extension stats while holding";
    EXPECT_EQ(r.heldExtensionPixels, 0u) << "nothing drawn right of the held live end";
    EXPECT_TRUE(r.resumed) << "the current 5m picture extends again";
    EXPECT_EQ(stats().errors.load(), 0u);
}

// ---------------------------------------------------------------- cost
// No QRhiBuffer churn in steady state: after one warm-up cycle (rollover, commit,
// L advance), 60 live versions through another full cycle reuse the live buffer
// sets, the pass uniforms and the live bin's cells: zero creations. Frames with
// no new version do no live work (no upload, no bin pass).
TEST_F(LiveNode, SixtyLiveUpdatesCreateNoBuffersAndIdleFramesDoNoLiveWork) {
    const int64_t tf = minute, T = kEpoch + 2 * kTileMs, tile1 = tiles::tileOfBucket(T / tf) - 1;
    const int64_t m0 = T - 12 * minute;
    frame().view = {double(T - 30 * minute), double(T), 99'800, 100'200};
    uint64_t version = 0;
    // One minute cycle starting at `open`: the minute grows, rolls over (pending),
    // commits, then L advances. `updates` versions in total.
    auto cycle = [&](int64_t open, int updates, int framesPerUpdate) {
        for (int u = 0; u < updates; ++u) {
            const int phase = u * 4 / updates; // 0-1 growing, 2 rolled over, 3 committed + L advanced
            const uint64_t observed = 2'000 + uint64_t(u % (updates / 2)) * 55'000 / uint64_t(updates / 2);
            if (phase < 2) show(tf, {tile1}, open, open, open, observed, ++version);
            else if (phase == 2) show(tf, {tile1}, open, open, open + minute, observed / 4 + 1'000, ++version);
            else show(tf, {tile1}, open + minute, open + minute, open + minute, observed / 4 + 15'000, ++version);
            for (int f = 0; f < framesPerUpdate; ++f) ASSERT_TRUE(render());
        }
    };
    cycle(m0, 20, 2); // warm-up: capacities settle
    const auto &st = stats();
    const uint64_t created = st.liveBufferCreations.load(), uploads = st.liveUploads.load();
    cycle(m0 + minute, 60, 1);
    EXPECT_EQ(st.liveUploads.load() - uploads, 60u);
    EXPECT_EQ(st.liveBufferCreations.load(), created) << "live buffers are reused in place";
    EXPECT_LE(st.liveSets.load(), 4u) << "two buffer sets per source rotate";
    EXPECT_EQ(st.liveVersion.load(), version) << "each version is drawn";
    // Idle frames: the same snapshot, no live work.
    const uint64_t passes = st.liveBinPasses.load(), uploadsNow = st.liveUploads.load();
    ASSERT_TRUE(render(10));
    EXPECT_EQ(st.liveUploads.load(), uploadsNow);
    EXPECT_EQ(st.liveBinPasses.load(), passes);
    EXPECT_EQ(st.errors.load(), 0u);
}

// ---------------------------------------------------------------- disconnect
// Owner decision 3: while disconnected, the last forming column stays drawn,
// frozen. The real controller on FakeChunkTransport: chunks and live frames
// arrive, the node draws the forming minute; the transport goes offline, time
// passes (the controller polls its live cadence) and the same column keeps
// drawing from the same version, with no live work and no loading over it.
// After reconnecting (fresh availability, a new-epoch frame) a new version draws.
class LiveNodeWithController : public testing::Test {
protected:
    ChunkStore store;
    FakeChunkTransport transport;
    ChunkFetcher fetcher{store, transport};
    std::deque<std::function<void()>> jobs;
    std::unique_ptr<SpanSourceCache> cache;
    std::unique_ptr<HeatmapSourceController> controller;
    std::unique_ptr<Scene> scene;
    Recording rec;
    size_t answered = 0;
    int64_t now = 1'000'000, cutoff = 0;
    const int64_t T = kEpoch + 2 * kTileMs;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        cutoff = T - 10 * minute;
        SpanSourceCache::Options options;
        options.executor = [this](std::function<void()> job, int) { jobs.push_back(std::move(job)); };
        cache = std::make_unique<SpanSourceCache>(options);
        HeatmapSourceController::Options c;
        c.capacityPollMs = 0;
        c.nowMs = [this] { return now; };
        c.composeNowNs = [] { return int64_t(0); };
        controller = std::make_unique<HeatmapSourceController>(store, fetcher, *cache, c);
        transport.goOnline();
        transport.push(availability(kEpoch, cutoff));
        drain();
        scene = std::make_unique<Scene>();
        ASSERT_TRUE(scene->create(QSize(480, 200))) << scene->error.toStdString();
        auto &f = scene->host->frame;
        f.capacity = controller->capacity();
        f.tfMs = minute;
        f.tickUnits = 500;
        f.view = {double(T - 40 * minute), double(T), 99'800, 100'200};
        controller->setView(kSymbol, minute, f.view.timeLoMs, f.view.timeHiMs);
    }
    void TearDown() override {
        scene.reset();
        controller.reset();
        jobs.clear();
        cache.reset();
        drain();
    }
    static void drain() {
        for (int i = 0; i < 48; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    }
    ChunkFramePtr chunk(const ChunkKey &key) const {
        auto f = std::make_shared<ChunkFrame>();
        f->key = key;
        const int64_t through = std::clamp(cutoff, key.startMs, key.startMs + kHourMs);
        f->state = {through == key.startMs + kHourMs, through, 1};
        f->contentHash = uint64_t(through);
        f->columns = minuteColumns(key.source, key.startMs, std::max(through, key.startMs + minute), 1, rec.shape);
        f->columns.columns.erase(std::remove_if(f->columns.columns.begin(), f->columns.columns.end(),
                                                [&](const auto &c) { return c.bucketStartMs >= through; }),
                                 f->columns.columns.end());
        f->columns.endMs = key.startMs + kHourMs;
        f->columns.scannedRanges.clear();
        if (through > key.startMs) f->columns.scannedRanges = {{key.startMs, through}};
        return f;
    }
    // The live tail: minutes [cutoff, open], the open one observed `observed` ms.
    ChunkFramePtr tail(const std::string &source, int64_t open, uint64_t revision, uint64_t observed) const {
        auto f = std::make_shared<ChunkFrame>();
        f->kind = ChunkKind::LiveColumn;
        f->key = {kSymbol, source, kMinuteMs, recording::floorDiv(open, kHourMs) * kHourMs};
        f->state = {false, cutoff, revision};
        f->columns = rec.minutes(source, cutoff, open, observed);
        for (auto &c : f->columns.columns) c.flags |= recording::kProvisional;
        return f;
    }
    void sendLive(int64_t open, uint64_t revision, uint64_t observed) {
        ASSERT_FALSE(transport.liveRequests.empty()) << "the controller subscribed the live edge";
        for (const auto *source : {&kCoarse, &kFine})
            transport.replyLive(transport.liveRequests.back().id, tail(*source, open, revision, observed));
        drain();
    }
    bool frame() {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) transport.reply(request.id, chunk(request.key(i)));
        }
        drain();
        for (int round = 0; round < 8 && !jobs.empty(); ++round) {
            auto queued = std::move(jobs);
            jobs.clear();
            for (auto &job : queued) job();
            drain();
        }
        scene->host->frame.spans = controller->latestSnapshot();
        scene->host->frame.live = controller->latestLive();
        if (!scene->frame()) return false;
        controller->pollCapacity();
        drain();
        return true;
    }
    void tick(int64_t ms = 1000) {
        now += ms;
        controller->pollLive();
        drain();
    }
    // The open minute's column is drawn by the live bin (not loading).
    bool formingDrawn(int64_t open) const {
        const int64_t mid = open + minute / 2;
        bool live = false, loading = false;
        for (const auto &s : scene->host->stats->segments()) {
            if (s.layer != 0 || s.loMs > mid || s.hiMs <= mid) continue;
            live = live || s.kind == Segment::Live;
            loading = loading || s.kind == Segment::Loading;
        }
        return live && !loading;
    }
};
TEST_F(LiveNodeWithController, DisconnectedKeepsTheLastFormingColumnDrawnFrozen) {
    for (int i = 0; i < 6; ++i) ASSERT_TRUE(frame());
    const int64_t open = cutoff + 2 * minute; // two pending minutes and the open one
    sendLive(open, 10, 20'000);
    for (int i = 0; i < 6; ++i) {
        tick();
        ASSERT_TRUE(frame());
    }
    sendLive(open, 11, 30'000);
    for (int i = 0; i < 4; ++i) {
        tick();
        ASSERT_TRUE(frame());
    }
    const auto &st = *scene->host->stats;
    ASSERT_TRUE(controller->latestLive()) << "the controller published the live window";
    ASSERT_TRUE(formingDrawn(open)) << "the forming minute is drawn by the live bin";
    const uint64_t version = st.liveVersion.load(), uploads = st.liveUploads.load(), passes = st.liveBinPasses.load();
    ASSERT_GT(version, 0u);
    const QImage before = scene->image;
    // Disconnect: the live edge freezes, time moves past the minute.
    transport.goOffline();
    drain();
    for (int i = 0; i < 90; ++i) {
        tick();
        ASSERT_TRUE(frame());
        ASSERT_TRUE(formingDrawn(open)) << "frame " << i << ": the last forming column stays drawn";
    }
    EXPECT_EQ(st.liveVersion.load(), version) << "frozen: no new version while disconnected";
    EXPECT_EQ(st.liveUploads.load(), uploads) << "no live work while frozen";
    EXPECT_EQ(st.liveBinPasses.load(), passes);
    // The forming column's pixels are unchanged.
    const int x = int((double(open + minute / 2) - scene->host->frame.view.timeLoMs) /
                      (scene->host->frame.view.timeHiMs - scene->host->frame.view.timeLoMs) * 480);
    int same = 0, compared = 0;
    for (int y = 10; y < 190; y += 4) {
        ++compared;
        same += scene->image.pixelColor(x, y) == before.pixelColor(x, y);
    }
    EXPECT_EQ(same, compared) << "the frozen column draws the same cells";
    // Reconnect: fresh availability and a new-epoch frame draw a new version.
    transport.goOnline();
    transport.push(availability(kEpoch, cutoff));
    drain();
    for (int i = 0; i < 4; ++i) {
        tick();
        ASSERT_TRUE(frame());
    }
    sendLive(open + minute, 1, 5'000); // a restarted server may lower the revision
    for (int i = 0; i < 4; ++i) {
        tick();
        ASSERT_TRUE(frame());
    }
    EXPECT_GT(st.liveVersion.load(), version) << "a new version after reconnecting";
    EXPECT_TRUE(formingDrawn(open + minute));
    EXPECT_EQ(st.errors.load(), 0u);
}
} // namespace

int main(int argc, char **argv) {
    // Offscreen unless set: Vulkan needs a real platform plugin (QT_QPA_PLATFORM=windows|xcb).
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    lab::selectQuickSceneGraph(); // before any QQuickWindow: Qt fixes the backend at the first one
    ::testing::InitGoogleTest(&argc, argv);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    return RUN_ALL_TESTS();
}
