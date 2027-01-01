// Keyboard view commands of the plot: the recent-candle fit (F) and the held-key pan
// (chart::KeyboardPan). Qt-free: chart core + QtCore only, with an injected frame clock.
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return {800, 400, 1}; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};

// Held bars only, as the series buffer answers: by start time, oldest first.
struct Candles final : chart::ICandleSource {
    std::vector<chart::CandleBar> bars;
    mutable int64_t oldestAsked = INT64_MAX;
    void add(int64_t start, int64_t end, double low, double high, double volume = 1) {
        chart::CandleBar bar;
        bar.timeStartMs = start;
        bar.timeEndMs = end;
        bar.open = bar.low = low;
        bar.close = bar.high = high;
        bar.volume = volume;
        bars.push_back(bar);
    }
    void visibleBars(const QString&, int64_t, int64_t start, int64_t end,
                     std::vector<chart::CandleBar>& out) const override {
        oldestAsked = std::min(oldestAsked, start);
        out.clear();
        for (const auto& bar : bars)
            if (bar.timeStartMs >= start && bar.timeStartMs <= end) out.push_back(bar);
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return bars.empty() ? 0 : bars.front().timeStartMs; }
    bool newestBar(const QString&, int64_t, chart::CandleBar& out) const override {
        if (bars.empty()) return false;
        out = bars.back();
        return true;
    }
};

struct ChartFixture : testing::Test {
    Environment env;
    Candles candles;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& view = *c.viewPtr();
    chart::ViewCommands& commands = c.commands();
    void SetUp() override {
        view.setPriceFit([this](qint64 start, qint64 end, double& lo, double& hi) {
            return c.priceFitter().autoPriceFit(start, end, lo, hi);
        });
        c.priceFitter().setCandleSource(&candles);
        view.setViewportSize(800, 400);
        view.enableAutoScroll(false);
        view.setAutoPriceScale(false);
        select("BTC-USD", 1000);
        view.setViewport(0, 100000, 50, 150); // 8 px per 1 s bar, 4 px per $1
        c.flags().markPriceKnown();
    }
    void select(const QString& symbol, int64_t tf) {
        c.session().setSymbol(symbol);
        c.session().timeframeMs = tf;
    }
    size_t candlesInView() const {
        return size_t(std::count_if(candles.bars.begin(), candles.bars.end(), [this](const chart::CandleBar& bar) {
            return bar.timeStartMs >= view.getVisibleTimeStart() && bar.timeEndMs <= view.getVisibleTimeEnd();
        }));
    }
    // The follow-live padding after `dataEnd`: 8% of the view, at least one bar.
    void expectPaddingAfter(int64_t dataEnd) {
        const double span = double(view.getVisibleTimeEnd() - view.getVisibleTimeStart());
        EXPECT_NEAR(double(view.getVisibleTimeEnd() - dataEnd),
                    std::max(double(c.session().timeframeMs), span * 0.08), 1.0);
    }
};

using RecentFit = ChartFixture;

TEST_F(RecentFit, FramesTheNewestHundredCandlesAndTheirPrices) {
    // Far older candles trade ten times higher: neither axis may include them.
    for (int i = 0; i < 300; ++i) candles.add(i * 1000, (i + 1) * 1000, i < 170 ? 1000 : 90, i < 170 ? 1010 : 110);
    const auto version = view.getViewportVersion();
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_EQ(view.getViewportVersion(), version + 1) << "one viewport change";
    EXPECT_NEAR(double(view.getVisibleTimeStart()), 200000, 2);
    EXPECT_NEAR(double(candlesInView()), 100, 1);
    expectPaddingAfter(300000);
    EXPECT_LT(view.getMinPrice(), 90);
    EXPECT_GT(view.getMaxPrice(), 110);
    EXPECT_LT(view.getMaxPrice() - view.getMinPrice(), 40) << "the candles fill the height";
    EXPECT_TRUE(view.autoPriceScale());
    EXPECT_FALSE(view.isAutoScrollEnabled()) << "a detached view stays detached";
}

// 26 fifteen-minute candles on each weekday. A window of 100 intervals would hold about 26.
TEST_F(RecentFit, CountsStockCandlesAcrossNightsAndWeekends) {
    constexpr int64_t quarter = 900'000, day = 86'400'000;
    select("EQ:ABC", quarter);
    for (int date = 0; date < 58; ++date) { // the last is a Tuesday: a weekend is inside the fit
        if (date % 7 >= 5) continue;
        const int64_t open = 1'000 * day + date * day + 58 * quarter;
        for (int i = 0; i < 26; ++i) candles.add(open + i * quarter, open + (i + 1) * quarter, 90, 110);
    }
    c.session().candleEndMs = candles.bars.back().timeEndMs;
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_NEAR(double(candlesInView()), 100, 1);
    expectPaddingAfter(candles.bars.back().timeEndMs);
    EXPECT_GT(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), 400 * quarter);
    EXPECT_GE(candles.oldestAsked, candles.bars.back().timeEndMs - 1600 * quarter) << "a bounded lookup";
}

TEST_F(RecentFit, CountsDailyCandlesAcrossWeekends) {
    constexpr int64_t day = 86'400'000;
    select("EQ:ABC", day);
    for (int date = 0; date < 400; ++date)
        if (date % 7 < 5) candles.add((1000 + date) * day, (1001 + date) * day, 90, 110);
    c.session().candleEndMs = candles.bars.back().timeEndMs;
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_NEAR(double(candlesInView()), 100, 1);
}

TEST_F(RecentFit, ShowsEveryCandleOfAShortSeries) {
    for (int i : {200, 201, 230, 239}) candles.add(i * 1000, (i + 1) * 1000, 90, 110);
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_NEAR(double(view.getVisibleTimeStart()), 200000, 2);
    EXPECT_EQ(candlesInView(), 4u);
    expectPaddingAfter(240000);
}

TEST_F(RecentFit, KeepsTheNewestCandlesWithinTheCameraLimit) {
    for (int i = 0; i < 300; ++i) candles.add(i * 1000, (i + 1) * 1000, 90, 110);
    view.setMaxTimeSpan(50000);
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_EQ(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), 50000);
    expectPaddingAfter(300000);
}

TEST_F(RecentFit, WhileFollowingTheNextLiveStepDoesNotMoveIt) {
    for (int i = 0; i < 300; ++i) candles.add(i * 1000, (i + 1) * 1000, 90, 110);
    view.enableAutoScroll(true);
    c.session().lastTradeMs = 300500; // a bucket that has no candle yet
    ASSERT_TRUE(commands.fitRecentCandles());
    EXPECT_TRUE(view.isAutoScrollEnabled());
    expectPaddingAfter(301000);
    const auto version = view.getViewportVersion();
    c.livePlacement().followGpuLive();
    EXPECT_EQ(view.getViewportVersion(), version);
}

TEST_F(RecentFit, WithoutADrawnCandleNothingChanges) {
    view.enableAutoScroll(true);
    const auto version = view.getViewportVersion();
    const auto unchanged = [&](const char* why) {
        EXPECT_FALSE(commands.fitRecentCandles()) << why;
        EXPECT_EQ(view.getViewportVersion(), version) << why;
        EXPECT_FALSE(view.autoPriceScale()) << why;
        EXPECT_TRUE(view.isAutoScrollEnabled()) << why;
    };
    unchanged("an empty series");
    c.priceFitter().setCandleSource(nullptr);
    unchanged("no candle source");
    c.priceFitter().setCandleSource(&candles);
    select("BTC-USD", 100);
    for (int i = 0; i < 50; ++i) candles.add(i * 100, (i + 1) * 100, 100, 100, 0);
    unchanged("only trade-free 100 ms buckets, which are not drawn");
    select("TICK:BTC-USD", 1000);
    candles.bars.back().volume = 1;
    unchanged("an axis that counts executions");
}

TEST_F(RecentFit, WithoutACandleAZoomGlideKeepsRunning) {
    c.zoom().zoomClicks(1, 400, 200);
    c.advanceFrame(40);
    ASSERT_TRUE(c.glide().time.active && c.glide().price.active);
    const auto before = c.camera().rasterCameraNow();
    const double progress = c.glide().time.progress;
    ASSERT_GT(progress, 0);
    ASSERT_LT(progress, 1);
    const auto version = view.getViewportVersion();
    EXPECT_FALSE(commands.fitRecentCandles());
    EXPECT_TRUE(c.glide().time.active && c.glide().price.active);
    const auto after = c.camera().rasterCameraNow();
    EXPECT_DOUBLE_EQ(after.drawnStartMs, before.drawnStartMs) << "the picture does not jump to the target";
    EXPECT_DOUBLE_EQ(after.drawnMinPrice, before.drawnMinPrice);
    EXPECT_EQ(view.getViewportVersion(), version);
    c.advanceFrame(60);
    EXPECT_GT(c.glide().time.progress, progress) << "the animation goes on";
    c.advanceFrame(300);
    EXPECT_FALSE(c.framePending());
}

TEST_F(RecentFit, AFitWithCandlesAndTheOtherFitsStillLandAGlide) {
    c.zoom().zoomClicks(1, 400, 200);
    ASSERT_TRUE(c.zoomGlide().gliding());
    EXPECT_FALSE(commands.fitView(true, true)) << "no live edge";
    EXPECT_FALSE(c.zoomGlide().gliding());
    for (int i = 0; i < 300; ++i) candles.add(i * 1000, (i + 1) * 1000, 90, 110);
    c.zoom().zoomClicks(1, 400, 200);
    ASSERT_TRUE(c.zoomGlide().gliding());
    EXPECT_TRUE(commands.fitRecentCandles());
    EXPECT_FALSE(c.zoomGlide().gliding());
}

struct Pan : ChartFixture {
    chart::KeyboardPan& pan = c.keyboardPan();
    qint64 now = 1000;
    int polishes = 0;
    void SetUp() override {
        ChartFixture::SetUp();
        QObject::connect(&pan, &chart::KeyboardPan::polishRequested, &c, [this] { ++polishes; });
    }
    bool press(int key, Qt::KeyboardModifiers modifiers = {}) { return pan.press(key, modifiers, false); }
    bool repeat(int key, Qt::KeyboardModifiers modifiers = {}) { return pan.press(key, modifiers, true); }
    bool release(int key) { return pan.release(key, false); }
    // Frames up to `ms` from now, one every `every` ms.
    void run(qint64 ms, qint64 every = 10) {
        c.advanceFrame(now);
        for (const qint64 end = now + ms; now < end;) c.advanceFrame(now += every);
    }
    qint64 start() const { return view.getVisibleTimeStart(); }
};

TEST_F(Pan, ATapMovesExactlyOneBarAndReleasesFollow) {
    struct { int key; Qt::KeyboardModifiers modifiers; qint64 shift; } taps[] = {
        {Qt::Key_Left, {}, -1000},                 {Qt::Key_Right, {}, 1000},
        {Qt::Key_Left, Qt::KeypadModifier, -1000}, // how macOS reports its arrow keys
        {Qt::Key_A, Qt::ShiftModifier, -1000},     {Qt::Key_D, Qt::ShiftModifier, 1000}};
    for (const auto& tap : taps) {
        SCOPED_TRACE(tap.key);
        view.setViewport(0, 100000, 50, 150);
        view.enableAutoScroll(true);
        EXPECT_TRUE(press(tap.key, tap.modifiers));
        EXPECT_EQ(start(), tap.shift) << "on the press, before any frame";
        EXPECT_EQ(view.getVisibleTimeEnd(), 100000 + tap.shift);
        EXPECT_FALSE(view.isAutoScrollEnabled());
        run(100);
        EXPECT_TRUE(release(tap.key));
        run(500);
        EXPECT_EQ(start(), tap.shift);
        EXPECT_DOUBLE_EQ(view.getMinPrice(), 50);
        EXPECT_FALSE(c.framePending());
    }
}

TEST_F(Pan, AVerticalTapReleasesTheAutoScaleAndTheMidLockButNotFollow) {
    for (int i = 0; i < 100; ++i) candles.add(i * 1000, (i + 1) * 1000, 90, 110);
    for (const bool lock : {false, true}) {
        for (const auto& [key, modifiers, direction] : {std::tuple{int(Qt::Key_Up), Qt::NoModifier, 1.0},
                                                        std::tuple{int(Qt::Key_S), Qt::ShiftModifier, -1.0}}) {
            SCOPED_TRACE(testing::Message() << "lock=" << lock << " key=" << key);
            c.midLock().release("test");
            view.setAutoPriceScale(false);
            view.setViewport(0, 100000, 50, 150);
            view.enableAutoScroll(true);
            if (lock) c.midLock().setEnabled(true);
            else view.setAutoPriceScale(true);
            EXPECT_TRUE(press(key, modifiers));
            release(key);
            EXPECT_NEAR(view.getMinPrice(), 50 + direction * 5, 1e-9) << "5% of the height";
            EXPECT_NEAR(view.getMaxPrice(), 150 + direction * 5, 1e-9);
            EXPECT_FALSE(view.autoPriceScale());
            EXPECT_FALSE(c.midLock().enabled());
            EXPECT_TRUE(view.isAutoScrollEnabled());
            EXPECT_EQ(start(), 0);
        }
    }
}

// One second past the delay moves kWidthsPerSec of the width whatever the frame rate, and no
// key repeat adds to it.
TEST_F(Pan, AHoldMovesAtTheSameSpeedAtEveryFrameRate) {
    for (const qint64 every : {4, 10, 40}) {
        SCOPED_TRACE(every);
        view.setViewport(0, 100000, 50, 150);
        press(Qt::Key_Right);
        run(chart::KeyboardPan::kHoldDelayMs, every);
        EXPECT_EQ(start(), 1000) << "still the tap";
        qint64 before = start();
        for (int frame = 0; frame < 1000 / every; ++frame) {
            EXPECT_TRUE(repeat(Qt::Key_Right));
            c.advanceFrame(now += every);
            EXPECT_GE(start(), before) << "never backwards";
            before = start();
        }
        EXPECT_NEAR(double(start()), 1000 + 100000 * chart::KeyboardPan::kWidthsPerSec, 250); // two pixels
        EXPECT_TRUE(c.framePending());
        release(Qt::Key_Right);
        const auto stopped = start();
        EXPECT_FALSE(c.framePending());
        run(1000, every);
        EXPECT_EQ(start(), stopped) << "no coast";
    }
}

TEST_F(Pan, AStalledFrameDoesNotJump) {
    press(Qt::Key_Right);
    run(400);
    const auto before = start();
    c.advanceFrame(now += 5000);
    EXPECT_LE(start() - before, 100000 * chart::KeyboardPan::kWidthsPerSec * chart::KeyboardPan::kMaxStepMs / 1000 + 250);
}

TEST_F(Pan, ARepeatWithoutItsPressNeverMoves) {
    for (const auto& [key, modifiers] : {std::pair{int(Qt::Key_Left), Qt::NoModifier},
                                         std::pair{int(Qt::Key_A), Qt::ShiftModifier}}) {
        EXPECT_TRUE(repeat(key, modifiers)) << "taken, so nothing else acts on it";
        run(500);
    }
    EXPECT_EQ(start(), 0);
    EXPECT_FALSE(pan.moving());
    EXPECT_EQ(polishes, 0);
}

TEST_F(Pan, LosingTheKeyboardStopsItForGood) {
    bool owned = true;
    pan.setOwnsKeys([&] { return owned; });
    press(Qt::Key_Right);
    run(400);
    const auto stopped = start();
    EXPECT_GT(stopped, 1000);
    owned = false;
    run(100);
    EXPECT_EQ(start(), stopped);
    EXPECT_FALSE(press(Qt::Key_Right));
    owned = true;
    EXPECT_TRUE(repeat(Qt::Key_Right)); // the key is still down
    run(500);
    EXPECT_EQ(start(), stopped);
}

TEST_F(Pan, ReleasingShiftEndsTheLettersOnly) {
    press(Qt::Key_D, Qt::ShiftModifier);
    press(Qt::Key_Up);
    run(400);
    release(Qt::Key_Shift);
    const auto time = start();
    const double low = view.getMinPrice();
    run(300);
    EXPECT_EQ(start(), time);
    EXPECT_GT(view.getMinPrice(), low) << "the arrow is still down";
    EXPECT_FALSE(repeat(Qt::Key_D)) << "a plain letter is not a pan key";
    release(Qt::Key_Up);
    EXPECT_FALSE(pan.moving());
}

TEST_F(Pan, OtherKeysAreNotTakenAndReplaceTheHold) {
    for (int key : {Qt::Key_W, Qt::Key_A, Qt::Key_S, Qt::Key_D, Qt::Key_P, Qt::Key_L}) EXPECT_FALSE(press(key));
    for (auto modifier : {Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier}) {
        EXPECT_FALSE(press(Qt::Key_Left, modifier));
        EXPECT_FALSE(press(Qt::Key_A, modifier | Qt::ShiftModifier));
    }
    EXPECT_EQ(start(), 0);
    press(Qt::Key_Right);
    EXPECT_FALSE(press(Qt::Key_Shift));
    EXPECT_TRUE(pan.moving()) << "Shift alone only starts a letter";
    EXPECT_FALSE(press(Qt::Key_P));
    EXPECT_FALSE(pan.moving());
}

TEST_F(Pan, AnExecutionAxisAndAMouseDragKeepTheirOwnMovement) {
    select("TICK:BTC-USD", 1000);
    EXPECT_FALSE(press(Qt::Key_Left));
    select("BTC-USD", 1000);
    press(Qt::Key_Right);
    run(400);
    const auto before = start();
    commands.beginPanAt(100, 100);
    run(300);
    commands.endPanAt();
    run(300);
    EXPECT_EQ(start(), before);
    EXPECT_FALSE(pan.moving());
}

TEST_F(Pan, AHeldKeyPassesZeroAndReversesAtOnce) {
    view.setViewport(0, 100000, 2, 102); // $2 is 8 px, less than one step
    press(Qt::Key_Down);
    EXPECT_NEAR(view.getMinPrice(), -3, 1e-9);
    run(600);
    EXPECT_LT(view.getMinPrice(), -4);
    EXPECT_NEAR(view.getMaxPrice() - view.getMinPrice(), 100, 1e-9);
    release(Qt::Key_Down);
    const double low = view.getMinPrice();
    press(Qt::Key_Up);
    EXPECT_NEAR(view.getMinPrice(), low + 5, 1e-9);
}

TEST_F(Pan, WithoutAKnownPriceOnlyTimeMoves) {
    c.flags().priceKnown = false;
    const auto version = view.getViewportVersion();
    press(Qt::Key_Up);
    EXPECT_EQ(view.getViewportVersion(), version);
    press(Qt::Key_Left);
    EXPECT_EQ(start(), -1000);
}
} // namespace
