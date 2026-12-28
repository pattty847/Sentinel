#include "render/heatmap/HeatmapLive.hpp"
#include "heatmap/BinCell.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

namespace {
using namespace heatmap;
constexpr int64_t first = 30'000'000; // absolute bucket, well away from zero

class ClosedLivePolicy : public testing::Test {
protected:
    std::shared_ptr<LiveLifetime> life = std::make_shared<LiveLifetime>();
    std::array<std::shared_ptr<LiveEpoch>, 5> epochs;
    void SetUp() override {
        for (auto &epoch : epochs) epoch = std::make_shared<LiveEpoch>();
    }
    static void install(LiveSourceSnapshot &source, SparseColumns data) {
        validate(data);
        source.gpu = std::make_shared<gpu::GpuSource>(gpu::buildGpuSource(data));
        source.commonUnits = std::llround(gpu::commonTick(*source.gpu) * source.gpu->priceScale);
        source.columns = std::make_shared<SparseColumns>(std::move(data));
    }
    template<class Edit>
    static void change(LiveSourceSnapshot &source, Edit edit) {
        auto data = *source.columns;
        edit(data);
        install(source, std::move(data));
    }
    LiveSnapshot window(int closed = 3, size_t sources = 2, int64_t tf = kMinuteMs) const {
        LiveSnapshot out;
        out.symbol = "BTC-USD";
        out.serial = 1;
        out.tfMs = out.resolution.tfMs = tf;
        out.resolution.priceScale = 100;
        const auto start = first * tf, end = start + (closed + 1) * tf;
        for (size_t i = 0; i < sources; ++i) {
            auto &s = out.sources.emplace_back();
            s.source = i == 0 ? "hmc2.deep" : i == 1 ? "hmc2.near" : "extra" + std::to_string(i);
            s.epoch = epochs.at(i);
            s.revision = 80;
            s.startMs = start;
            s.openEndMs = end;
            SparseColumns data{out.symbol, i ? "near" : "deep", tf, start, end, {}, {{start, end}}};
            for (int j = 0; j <= closed; ++j) {
                const auto observed = uint64_t(j == closed ? 1000 : tf);
                NativeColumn n;
                n.grid = {7 + uint64_t(i), i ? 100 : 500, 100};
                n.baseRow = i ? 95 : 19;
                n.observedMs = observed;
                n.coverage[0] = n.coverage[1] = {{n.baseRow, n.baseRow + 15, observed}};
                n.entries = {{0, recording::encodeSize(i ? 2 : 12)},
                             {packRowSide(n.baseRow, n.baseRow, true), recording::encodeSize(1)}};
                const auto flags = recording::kProvisional | (j == closed ? recording::kPartial : 0u);
                data.columns.push_back({start + j * tf, observed, flags, {std::move(n)}});
            }
            install(s, std::move(data));
        }
        return out;
    }
    LiveSnapshot publish(LiveSnapshot data, uint64_t version, const LiveSnapshot *previous = nullptr) const {
        data.version = version;
        data.continuity = closedContinuity(data, {life, version}, previous);
        return data;
    }
};

TEST_F(ClosedLivePolicy, FormingUpdatesCarryEveryClosedBucketWithinTheDrawLimits) {
    for (int count : {1, 64}) {
        const auto old = publish(window(count, 4), 7);
        auto next = window(count, 4);
        change(next.sources.front(), [](auto &c) { ++c.columns.back().native[0].entries[0].code; });
        next.sources.front().revision = 1; // only the controller orders publications
        const auto run = publish(next, 8, &old).continuity;
        for (int i = 0; i < count; ++i) EXPECT_EQ(run.start(first + i), 7u) << i;
        EXPECT_EQ(run.start(first - 1), 0u);
        EXPECT_EQ(run.start(first + count), 0u);
        EXPECT_EQ(run.start(INT64_MIN), 0u);
        EXPECT_EQ(run.start(INT64_MAX), 0u);
    }
    EXPECT_EQ(publish(window(0), 7).continuity.count, 0);
    EXPECT_EQ(publish(window(65), 7).continuity.count, 0);
    EXPECT_EQ(publish(window(3, 5), 7).continuity.count, 0);
}

TEST_F(ClosedLivePolicy, HiddenCorrectionAndReturnToTheOldValueStartSeparateRuns) {
    const auto a = publish(window(), 7);
    auto corrected = a;
    change(corrected.sources[1], [](auto &c) { ++c.columns[1].native[0].entries[1].code; });
    const auto b = publish(corrected, 8, &a);
    const auto before = binCell(a.sources[1].columns->columns[1], 95, 1);
    const auto after = binCell(b.sources[1].columns->columns[1], 95, 1);
    ASSERT_TRUE(before.valid && after.valid);
    ASSERT_EQ(before.code, after.code);
    ASSERT_NE(before.ask, after.ask);
    EXPECT_EQ(b.continuity.start(first + 1), 8u);
    const auto back = publish(a, 9, &b);
    const auto stable = publish(a, 10, &back);
    const auto &run = stable.continuity;
    EXPECT_EQ(run.start(first), 7u);
    EXPECT_EQ(run.start(first + 2), 7u);
    const auto since = run.start(first + 1);
    EXPECT_EQ(since, 9u);
    EXPECT_FALSE(run.includes(a.continuity.publication, since));
    EXPECT_FALSE(run.includes(b.continuity.publication, since));
    EXPECT_TRUE(run.includes(back.continuity.publication, since));
    EXPECT_TRUE(run.includes(stable.continuity.publication, since));
    EXPECT_FALSE(run.includes({life, 11}, since));
    EXPECT_FALSE(run.includes({life, 0}, since));
    EXPECT_FALSE(run.includes({life, 10}, 0));
}

TEST_F(ClosedLivePolicy, ExactNumeratorsMatterEvenWhenTheUploadBytesMatch) {
    auto data = window();
    change(data.sources[0], [](auto &c) {
        auto &n = c.columns.front().native[0];
        n.composed = true;
        n.numerators = {700'000, 10'000};
    });
    const auto a = publish(data, 7);
    change(data.sources[0], [](auto &c) {
        auto &value = c.columns.front().native[0].numerators[0];
        value = std::nextafter(value, 800'000.0L);
    });
    ASSERT_EQ(a.sources[0].gpu->entries, data.sources[0].gpu->entries);
    const auto b = publish(data, 8, &a);
    EXPECT_EQ(b.continuity.start(first), 8u);
    EXPECT_EQ(b.continuity.start(first + 1), 7u);
}

TEST_F(ClosedLivePolicy, MissingAndIncompleteInputsBreakOnlyTheirBucket) {
    const auto a = publish(window(), 7);
    auto check = [&](const char *reason, auto edit) {
        SCOPED_TRACE(reason);
        auto data = a;
        change(data.sources[1], edit);
        const auto b = publish(data, 8, &a);
        EXPECT_EQ(b.continuity.start(first), 7u);
        EXPECT_EQ(b.continuity.start(first + 1), 0u);
        EXPECT_EQ(b.continuity.start(first + 2), 7u);
        EXPECT_EQ(publish(a, 9, &b).continuity.start(first + 1), 9u);
    };
    check("gap", [](auto &c) { c.columns.erase(c.columns.begin() + 1); });
    check("omission", [](auto &c) {
        c.columns.erase(c.columns.begin() + 1);
        c.scannedRanges = {{c.startMs, c.startMs + c.tfMs}, {c.startMs + 2 * c.tfMs, c.endMs}};
    });
    check("partial", [](auto &c) { c.columns[1].flags |= recording::kPartial; });
    check("approximate", [](auto &c) { c.columns[1].flags |= recording::kApproximateCoverage; });
    check("entry duration", [](auto &c) { c.columns[1].native[0].entryCoveredMs = {1, kMinuteMs}; });
    check("side coverage", [](auto &c) { --c.columns[1].native[0].coverage[1][0].coveredMs; });
    check("observation", [](auto &c) {
        auto &n = c.columns[1].native[0];
        n.observedMs = --c.columns[1].observedMs;
        n.coverage[0][0].coveredMs = n.coverage[1][0].coveredMs = n.observedMs;
    });
}

TEST_F(ClosedLivePolicy, AFormingChangeCanInvalidateTheWholePass) {
    const auto a = publish(window(), 7);
    auto wide = a;
    change(wide.sources[0], [](auto &c) {
        auto &n = c.columns.back().native[0];
        n.entries[1].rowSide = packRowSide(70'000, n.baseRow, true);
        for (auto &side : n.coverage) side[0].hi = 70'000;
    });
    ASSERT_FALSE(a.sources[0].gpu->wide);
    ASSERT_TRUE(wide.sources[0].gpu->wide);
    auto reordered = a;
    change(reordered.sources[1], [](auto &c) { c.columns.back().native[0].grid.rowTickUnits = 1000; });
    std::sort(reordered.sources.begin(), reordered.sources.end(),
              [](const auto &x, const auto &y) { return x.commonUnits > y.commonUnits; });
    ASSERT_EQ(reordered.sources[0].source, a.sources[1].source);
    for (const auto *next : {&wide, &reordered}) {
        const auto run = publish(*next, 8, &a).continuity;
        for (int i = 0; i < 3; ++i) EXPECT_EQ(run.start(first + i), 8u);
    }
    auto prefix = window(3, 2, 5 * kMinuteMs);
    for (auto &s : prefix.sources) s.openEndMs -= 4 * kMinuteMs;
    const auto coarse = publish(prefix, 7);
    for (auto &s : prefix.sources) s.openEndMs += kMinuteMs;
    EXPECT_EQ(publish(prefix, 8, &coarse).continuity.start(first), 7u);
    EXPECT_EQ(publish(window(4), 8, &a).continuity.start(first), 8u);
}

TEST_F(ClosedLivePolicy, ContinuityRequiresAnAdjacentPublicationAndCurrentOwners) {
    const auto a = publish(window(), 7);
    EXPECT_EQ(publish(a, 8).continuity.start(first), 8u); // cold worker
    EXPECT_EQ(publish(a, 9, &a).continuity.start(first), 9u);
    EXPECT_EQ(publish(a, 6, &a).continuity.start(first), 6u);
    const auto last = publish(a, UINT64_MAX);
    EXPECT_EQ(publish(a, 0, &last).continuity.start(first), 0u);
    auto check = [&](auto edit, uint64_t expected) {
        auto data = a;
        edit(data);
        EXPECT_EQ(publish(data, 8, &a).continuity.start(first), expected);
    };
    check([](auto &s) { ++s.serial; }, 8);
    check([](auto &s) { s.sources.pop_back(); }, 8);
    check([&](auto &s) { s.sources[1].epoch = epochs[2]; }, 8);
    check([](auto &s) { s.sources[1].epoch.reset(); }, 0);
    check([](auto &s) { s.sources[1].carried = true; }, 0);
    check([](auto &s) { s.sources[1].gpu.reset(); }, 0);
    check([](auto &s) { ++s.sources[0].startMs; }, 0);
    const auto other = std::make_shared<LiveLifetime>();
    const auto replacement = closedContinuity(a, {other, 8}, &a);
    EXPECT_EQ(replacement.start(first), 8u);
    EXPECT_FALSE(replacement.includes({life, 8}, 8));
    life.reset();
    EXPECT_FALSE(a.continuity.includes(a.continuity.publication, 7));
    epochs[1].reset();
    EXPECT_FALSE(currentEpochs(a));
}
} // namespace
