// S6b: GridViewState clamps (interaction spec rules 1, 2 and 9). The GPU heatmap
// sets a maximum time span; every viewport (the zoom ladder and gestures, the Agent API,
// direct views) goes through setViewport, which clamps about the centre. Without
// one nothing is clamped. The zoom input itself (smooth zoom, slice A2) is
// UnifiedGridRenderer's: its limits are tested in test_ugr_gpu.cpp.
#include "render/GridViewState.hpp"
#include <QCoreApplication>
#include <gtest/gtest.h>
#include <cmath>
#include <limits>

namespace {
constexpr qint64 kMinute = 60'000;
struct Counter { // viewportChanged emissions
    int n = 0;
    explicit Counter(GridViewState &state) {
        QObject::connect(&state, &GridViewState::viewportChanged, &state, [this] { ++n; });
    }
    int count() const { return n; }
};
struct View {
    GridViewState state;
    View() {
        state.setViewportSize(1000, 500);
        state.setViewport(0, 600 * kMinute, 100'000, 100'500);
    }
    double time() const { return double(state.getVisibleTimeEnd() - state.getVisibleTimeStart()); }
    double price() const { return state.getMaxPrice() - state.getMinPrice(); }
};

TEST(GridViewStateClamps, DirectViewportsClampAboutTheirCentre) {
    View v;
    v.state.setMaxTimeSpan(1000 * kMinute);
    Counter changed(v.state);
    v.state.setViewport(0, 5000 * kMinute, 90'000, 110'000); // e.g. POST /api/v1/viewport
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(v.time(), 1000.0 * kMinute);
    EXPECT_EQ(v.state.getVisibleTimeStart(), 2000 * kMinute);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 90'000) << "price has no maximum";
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 110'000);
}

TEST(GridViewStatePrices, KeepsTheWindowInsteadOfOneItCannotHold) {
    View v;
    v.state.setMaxPriceMagnitude(1e9);
    v.state.setViewport(0, 600 * kMinute, -1e9, 1e9);
    EXPECT_DOUBLE_EQ(v.price(), 2e9) << "the whole range is a view";
    v.state.setViewport(0, 600 * kMinute, -40, 80);
    constexpr double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    for (const auto& [lo, hi] : {std::pair{nan, nan}, {-40.0, inf}, {80.0, -40.0}, {80.0, 80.0}, {-40.0, 1.01e9},
                                 {100'000.0, std::nextafter(100'000.0, inf)}}) {
        v.state.setViewport(60 * kMinute, 600 * kMinute, lo, hi);
        EXPECT_DOUBLE_EQ(v.state.getMinPrice(), -40);
        EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 80);
        EXPECT_EQ(v.state.getVisibleTimeStart(), 60 * kMinute) << "the time applies";
    }
}

// A symbol with a finer price scale holds smaller prices: only a view past them moves.
TEST(GridViewStatePrices, AScaleChangeMovesOnlyAViewPastItsPrices) {
    View v; // 100,000 to 100,500
    Counter changed(v.state);
    v.state.setMaxPriceMagnitude(1e6);
    EXPECT_EQ(changed.count(), 0);
    v.state.setMaxPriceMagnitude(100'400);
    EXPECT_EQ(changed.count(), 1);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 100'000);
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 100'400);
    v.state.setMaxPriceMagnitude(10);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), -10) << "nothing of the view is left: all the prices";
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 10);
    // A view that waits for its own price stays, but the bound holds for whatever replaces it.
    const int changes = changed.count();
    v.state.setMaxPriceMagnitude(5, true);
    EXPECT_EQ(changed.count(), changes);
    v.state.setViewport(0, 600 * kMinute, -6, 6);
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 10);
    v.state.setViewport(0, 600 * kMinute, 1, 2);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 1);
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 2);
}

TEST(GridViewStatePrices, ADragStopsWhereItsReleaseCouldNoLongerCommit) {
    View v;
    v.state.setMaxPriceMagnitude(1000);
    v.state.setViewport(0, 600 * kMinute, -100, 400); // one price per pixel
    v.state.handlePanStart(QPointF(500, 250));
    v.state.handlePanMove(QPointF(500, 800)); // 550 up: -100 + 550 to 950
    EXPECT_EQ(v.state.getPanVisualOffset().y(), 550);
    v.state.handlePanMove(QPointF(500, 900));
    EXPECT_EQ(v.state.getPanVisualOffset().y(), 550);
    v.state.handlePanMove(QPointF(500, 890));
    EXPECT_EQ(v.state.getPanVisualOffset().y(), 540) << "the way back is open at once";
    v.state.handlePanEnd(true);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 440);
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 940);
}

TEST(GridViewStateClamps, NewLimitsReclampTheCurrentViewOnce) {
    View v; // 600 minutes
    Counter changed(v.state);
    const uint64_t version = v.state.getViewportVersion();
    v.state.setMaxTimeSpan(300 * kMinute); // e.g. a narrower chart or a finer timeframe
    EXPECT_EQ(changed.count(), 1);
    EXPECT_GT(v.state.getViewportVersion(), version);
    EXPECT_EQ(v.time(), 300.0 * kMinute);
    EXPECT_EQ(v.state.getVisibleTimeStart(), 150 * kMinute);
    v.state.setMaxTimeSpan(300 * kMinute);
    EXPECT_EQ(changed.count(), 1) << "unchanged limits do not touch the view";
}

TEST(GridViewStateClamps, WithoutLimitsNothingIsClamped) {
    View v; // no limits set
    v.state.setViewport(0, 9000 * kMinute, 1, 900'000);
    EXPECT_EQ(v.time(), 9000.0 * kMinute);
    EXPECT_DOUBLE_EQ(v.price(), 899'999);
}

// Auto price scale: the fit replaces the
// price inside setViewport (one change), drags and keyboard pans are time only; off,
// drags pan price again.
struct AutoView : View {
    int fits = 0;
    bool haveFit = true;
    AutoView() {
        // A fit that depends on the time range: [start / 1e6, start / 1e6 + 100).
        state.setPriceFit([this](qint64 start, qint64, double &lo, double &hi) {
            ++fits;
            if (!haveFit) return false;
            lo = double(start) / 1e6;
            hi = lo + 100;
            return true;
        });
        state.setAutoPriceScale(true);
    }
};

TEST(GridViewStateAutoPrice, SetViewportTakesThePriceFromTheFitInOneChange) {
    AutoView v;
    Counter changed(v.state);
    v.state.setViewport(60 * kMinute, 600 * kMinute, 1, 2);
    EXPECT_EQ(changed.count(), 1);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 3.6);
    EXPECT_DOUBLE_EQ(v.state.getMaxPrice(), 103.6);
    v.state.setViewport(60 * kMinute, 600 * kMinute, 7, 8);
    EXPECT_EQ(changed.count(), 1) << "the fit unchanged: no change";
    v.haveFit = false; // nothing to fit: the given price stays
    v.state.setViewport(60 * kMinute, 600 * kMinute, 7, 8);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 7);
    v.state.setAutoPriceScale(false);
    v.haveFit = true;
    const int fits = v.fits;
    v.state.setViewport(0, 600 * kMinute, 9, 10);
    EXPECT_EQ(v.fits, fits) << "off: no fit";
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 9);
}

TEST(GridViewStateAutoPrice, DragsAndKeyboardPansMoveTimeOnly) {
    AutoView v;
    v.state.setViewport(0, 600 * kMinute, 0, 1); // fitted: 0..100
    int priceSignals = 0;
    QObject::connect(&v.state, &GridViewState::priceInteracted, &v.state, [&] { ++priceSignals; });
    v.state.handlePanStart(QPointF(500, 250));
    v.state.handlePanMove(QPointF(400, 400));
    EXPECT_EQ(v.state.getPanVisualOffset(), QPointF(-100, 0)) << "no vertical offset";
    v.state.handlePanEnd(true);
    EXPECT_EQ(v.state.getVisibleTimeStart(), 60 * kMinute);
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 3.6) << "the fit for the new time range";
    const uint64_t version = v.state.getViewportVersion();
    v.state.panUp();
    v.state.panDown();
    EXPECT_EQ(v.state.getViewportVersion(), version) << "no keyboard vertical pan";
    EXPECT_EQ(priceSignals, 0);
    EXPECT_TRUE(v.state.autoPriceScale());
}

TEST(GridViewStateAutoPrice, OffDragsPanPriceAgain) {
    AutoView v;
    v.state.setViewport(0, 600 * kMinute, 1, 2); // fitted: 0..100
    int offSignals = 0;
    QObject::connect(&v.state, &GridViewState::autoPriceScaleChanged, &v.state, [&] { ++offSignals; });
    v.state.setAutoPriceScale(false);
    EXPECT_EQ(offSignals, 1);
    v.state.handlePanStart(QPointF(500, 250));
    v.state.handlePanMove(QPointF(500, 300));
    EXPECT_EQ(v.state.getPanVisualOffset(), QPointF(0, 50));
    v.state.handlePanEnd(true);
}
TEST(GridViewStateAutoPrice, TheFitFollowsTheDisplayedWindowDuringADrag) {
    AutoView v;
    v.state.setViewport(0, 600 * kMinute, 0, 1); // fitted: 0..100
    Counter changed(v.state);
    v.state.handlePanStart(QPointF(500, 250));
    v.state.handlePanMove(QPointF(400, 250)); // 100 px of 1000: 60 minutes later on screen
    EXPECT_EQ(v.state.displayedTimeWindow(), std::make_pair(qint64(60 * kMinute), qint64(660 * kMinute)));
    EXPECT_EQ(v.state.getVisibleTimeStart(), 0) << "committed only at release";
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 3.6) << "fitted to the window on screen, before release";
    EXPECT_EQ(changed.count(), 1);
    v.state.handlePanMove(QPointF(400, 300)); // vertical only: no refit
    EXPECT_EQ(changed.count(), 1);
    v.state.handlePanEnd(false); // cancelled: the committed window's fit again
    EXPECT_DOUBLE_EQ(v.state.getMinPrice(), 0);
    EXPECT_EQ(v.state.displayedTimeWindow(), std::make_pair(qint64(0), qint64(600 * kMinute)));
}
TEST(GridViewStatePlacement, AnIdenticalExplicitWindowEndsThePreviousPlacement) {
    GridViewState view;
    view.setViewport(1, 600001, 90, 110);
    const auto placement = view.placementVersion(), viewport = view.getViewportVersion();
    view.setViewport(1, 600001, 90, 110);
    EXPECT_EQ(view.placementVersion(), placement + 1);
    EXPECT_EQ(view.getViewportVersion(), viewport) << "no content change or extra signal";
    view.setViewport(300001, 900001, 90, 110, true); // automatic follow step
    EXPECT_EQ(view.placementVersion(), placement + 1);
    EXPECT_EQ(view.getViewportVersion(), viewport + 1);
    view.setViewport(300001, 900001, 89, 111, true); // automatic refit
    EXPECT_EQ(view.placementVersion(), placement + 1);
}

// The camera revision describes the camera (time and price bounds), not the surface.
TEST(GridViewStateRevision, AResizeLeavesTheCameraRevision) {
    View v;
    Counter changed(v.state);
    const uint64_t camera = v.state.getViewportVersion(), size = v.state.sizeRevision();
    v.state.setViewportSize(1200, 700);
    EXPECT_EQ(v.state.getViewportVersion(), camera);
    EXPECT_EQ(v.state.sizeRevision(), size + 1);
    EXPECT_EQ(changed.count(), 0);
    v.state.setViewportSize(1200, 700);
    EXPECT_EQ(v.state.sizeRevision(), size + 1) << "the same size: no change";
    v.state.setViewportSize(0, 700);
    EXPECT_EQ(v.state.sizeRevision(), size + 1) << "an empty surface is ignored";
}

// Every committed camera change advances the revision exactly once and emits
// viewportChanged exactly once, with the revision already advanced in the handler;
// a step that changes no bounds does neither.
TEST(GridViewStateRevision, EveryPathPublishesOneRevisionPerSignal) {
    View v;
    int emitted = 0;
    uint64_t seen = 0;
    QObject::connect(&v.state, &GridViewState::viewportChanged, &v.state, [&] {
        ++emitted;
        seen = v.state.getViewportVersion();
    });
    const auto step = [&](const char* name, int expected, auto&& action) {
        const uint64_t before = v.state.getViewportVersion();
        const int emittedBefore = emitted;
        action();
        EXPECT_EQ(emitted - emittedBefore, expected) << name;
        EXPECT_EQ(v.state.getViewportVersion() - before, uint64_t(expected)) << name;
        if (expected) EXPECT_EQ(seen, v.state.getViewportVersion()) << name;
    };
    step("new bounds", 1, [&] { v.state.setViewport(0, 300 * kMinute, 100'000, 100'400); });
    step("same bounds", 0, [&] { v.state.setViewport(0, 300 * kMinute, 100'000, 100'400); });
    step("same bounds, kept placement", 0, [&] { v.state.setViewport(0, 300 * kMinute, 100'000, 100'400, true); });
    step("limits reclamp", 1, [&] { v.state.setMaxTimeSpan(200 * kMinute); });
    step("limits and view", 1, [&] { v.state.setViewportAndMaxTimeSpan(0, 100 * kMinute, 100'000, 100'200, 0); });
    step("pan left", 1, [&] { v.state.panLeft(); });
    step("pan right", 1, [&] { v.state.panRight(); });
    step("pan up", 1, [&] { v.state.panUp(); });
    step("pan down", 1, [&] { v.state.panDown(); });
    step("resize", 0, [&] { v.state.setViewportSize(1200, 700); });
    step("same size", 0, [&] { v.state.setViewportSize(1200, 700); });
    step("drag move", 0, [&] {
        v.state.handlePanStart(QPointF(500, 250));
        v.state.handlePanMove(QPointF(400, 300));
    });
    step("drag release", 1, [&] { v.state.handlePanEnd(true); });
    step("cancelled drag", 0, [&] {
        v.state.handlePanStart(QPointF(500, 250));
        v.state.handlePanMove(QPointF(400, 300));
        v.state.handlePanEnd(false);
    });
    step("raster anchor", 0, [&] { v.state.setRasterAnchor(0.25, 0.75); });
    // Auto price scale: the fit for the window on screen during a drag, and the
    // committed window's fit again when the drag is cancelled.
    v.state.setPriceFit([](qint64 start, qint64, double& lo, double& hi) {
        lo = double(start) / 1e6;
        hi = lo + 100;
        return true;
    });
    step("auto price scale on", 0, [&] { v.state.setAutoPriceScale(true); });
    step("refit", 1, [&] { v.state.setViewport(0, 100 * kMinute, 1, 2, true); });
    step("drag fit", 1, [&] {
        v.state.handlePanStart(QPointF(500, 250));
        v.state.handlePanMove(QPointF(400, 250));
    });
    step("drag cancel refit", 1, [&] { v.state.handlePanEnd(false); });
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
