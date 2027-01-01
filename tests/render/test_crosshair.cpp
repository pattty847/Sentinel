// The crosshair's Qt-free policy (chart/core/Crosshair.hpp): guides on the free pointer,
// values read from the drawn camera, and readout text in chart units and time precision.
#include "chart/core/Crosshair.hpp"
#include <gtest/gtest.h>
#include <limits>
#include <string>

namespace {
using namespace chart::crosshair;

// 1 s columns of 10 device px, $0.5 rows of 4 device px, at 2x; the plot is 800 x 600 device px.
chart_raster::RasterCamera camera() {
    chart_raster::RasterCamera cam;
    cam.valid = true;
    cam.dpr = 2;
    cam.widthDev = 800;
    cam.heightDev = 600;
    cam.tfMs = 1000;
    cam.tick = 0.5;
    cam.colPx = 10;
    cam.rowPx = 4;
    cam.colPxF = 10;
    cam.rowPxF = 4;
    cam.leftF = 1.7e12 / 1000 * 10;     // the left edge at 1.7e12 ms
    cam.topF = 100000.0 / 0.5 * 4;      // the top edge at $100,000
    return cam;
}

std::string price(double value, double tick, sentinel::PriceDisplayUnit unit = {}) {
    char out[kTextCap];
    const int n = formatPrice(value, tick, unit, out);
    return {out, size_t(n)};
}

std::string time(double ms, int64_t tf, int offset = 0) {
    char out[kTextCap];
    const int n = formatTime(ms, tf, offset, out);
    return {out, size_t(n)};
}
} // namespace

TEST(Crosshair, GuidesSitOnThePointersDevicePixelAndReadTheDrawnCameraThere) {
    const auto cam = camera();
    const auto g = place(cam, {true, 100.3, 50.7}, cam.widthDev, cam.heightDev);
    ASSERT_TRUE(g.shown);
    EXPECT_EQ(g.xDev, 200) << "floor(100.3 * 2)";
    EXPECT_EQ(g.yDev, 101) << "floor(50.7 * 2)";
    // Free, not snapped: the readout is the pointer's own value, between rows and columns.
    EXPECT_DOUBLE_EQ(g.timeMs, cam.timeAtXDev(200.6));
    EXPECT_DOUBLE_EQ(g.price, cam.priceAtYDev(101.4));
    EXPECT_NEAR(g.timeMs, 1.7e12 + 20060, 1e-3);
    EXPECT_NEAR(g.price, 100000 - 101.4 / 4 * 0.5, 1e-9);
}

TEST(Crosshair, ACameraMovingUnderAStillPointerChangesTheReadoutNotTheGuides) {
    auto cam = camera();
    const Pointer still{true, 300, 200};
    const auto before = place(cam, still, cam.widthDev, cam.heightDev);
    cam.leftF += 37.5; // a pan or glide: the drawn window moves
    cam.topF -= 12.25;
    const auto after = place(cam, still, cam.widthDev, cam.heightDev);
    EXPECT_EQ(after.xDev, before.xDev);
    EXPECT_EQ(after.yDev, before.yDev);
    EXPECT_NEAR(after.timeMs - before.timeMs, 37.5 / 10 * 1000, 1e-3);
    EXPECT_NEAR(after.price - before.price, -12.25 / 4 * 0.5, 1e-9);
}

// A drawing or a measurement that takes a candle's price puts the row on exactly that price.
TEST(Crosshair, APriceOfItsOwnTakesTheRowAndIsReadUnrounded) {
    auto cam = camera();
    Pointer at{true, 100.3, 50.7};
    const auto free = place(cam, at, cam.widthDev, cam.heightDev);
    at.price = 99990.123456789;
    const auto held = place(cam, at, cam.widthDev, cam.heightDev);
    EXPECT_EQ(held.price, 99990.123456789);
    EXPECT_EQ(held.yDev, 79) << "(100000 - price) / 0.5 * 4 = 79.01";
    EXPECT_EQ(held.xDev, free.xDev);
    EXPECT_EQ(held.timeMs, free.timeMs);
    cam.topF += 8; // the camera moves under it: the row stays on the price
    EXPECT_EQ(place(cam, at, cam.widthDev, cam.heightDev).yDev, 87);
    at.price = 100001; // above the plot: the row is the pointer's again
    EXPECT_EQ(place(camera(), at, cam.widthDev, cam.heightDev), free);
    at.timeOnly = true;
    EXPECT_EQ(place(cam, at, cam.widthDev, cam.heightDev).price, 0);
}

TEST(Crosshair, OnACandleOnlyTheColumnAndTheTimeMove) {
    const auto cam = camera();
    const auto free = place(cam, {true, 100.3, 50.7}, cam.widthDev, cam.heightDev);
    const Bar bar{1'700'000'020'000, 1'700'000'021'000, 1000};
    ASSERT_TRUE(bar.holds(free.timeMs, cam.tfMs));
    const auto on = onBar(free, bar, 204, cam.widthDev);
    EXPECT_TRUE(on.onBar);
    EXPECT_EQ(on.xDev, 204);
    EXPECT_DOUBLE_EQ(on.timeMs, double(bar.startMs));
    EXPECT_EQ(on.yDev, free.yDev);
    EXPECT_EQ(on.price, free.price);
    for (const int outside : {-1, cam.widthDev}) EXPECT_EQ(onBar(free, bar, outside, cam.widthDev), free) << outside;
    EXPECT_EQ(onBar({}, bar, 204, cam.widthDev), Guides{}) << "hidden guides stay hidden";
}

TEST(Crosshair, ACandleHoldsItsOwnIntervalAtItsOwnTimeframe) {
    const Bar bar{1000, 1600, 1000}; // a shortened one
    EXPECT_TRUE(bar.holds(1000, 1000));
    EXPECT_TRUE(bar.holds(1599.9, 1000));
    EXPECT_FALSE(bar.holds(1600, 1000)) << "the end belongs to what follows";
    EXPECT_FALSE(bar.holds(999.9, 1000));
    EXPECT_FALSE(bar.holds(1200, 500)) << "a frame of another timeframe";
    EXPECT_FALSE(Bar{}.holds(0, 0)) << "no candle";
    EXPECT_EQ(bar.coverFrom(1300), 1000);
    EXPECT_EQ(bar.coverFrom(500), 500);
    EXPECT_EQ(Bar{}.coverFrom(500), 500);
}

// A UTC day candle starts at 19:00 the evening before in New York: the date alone would name
// the wrong day.
TEST(Crosshair, ADayCandleThatStartsInsideTheZonesDayShowsItsClock) {
    constexpr int64_t day = 86'400'000, start = 1'766'016'000'000; // 2025-12-18 00:00 UTC
    TimeReadout read{true, 0, double(start), day, 0, 0, true};
    EXPECT_EQ(time(read.timeMs, read.precisionMs(), read.offsetSeconds), "2025-12-18");
    read.offsetSeconds = -5 * 3600;
    EXPECT_EQ(time(read.timeMs, read.precisionMs(), read.offsetSeconds), "2025-12-17 19:00");
    read.timeMs += 5 * 3'600'000; // a stock's day starts at New York's midnight
    EXPECT_EQ(time(read.timeMs, read.precisionMs(), read.offsetSeconds), "2025-12-18");
    read.timeMs += 1;
    read.onBar = false;
    EXPECT_EQ(read.precisionMs(), day) << "a free guide keeps the interval's precision";
    read = {true, 0, double(start), 3'600'000, 1800, 0, true};
    EXPECT_EQ(read.precisionMs(), 3'600'000) << "below a day the clock always shows";
}

TEST(Crosshair, HiddenOutsideThePlotOffThePointerOrWithoutAMappableCamera) {
    const auto cam = camera();
    EXPECT_FALSE(place(cam, {false, 10, 10}, 800, 600).shown) << "the pointer left";
    EXPECT_FALSE(place(cam, {true, -0.1, 10}, 800, 600).shown);
    EXPECT_FALSE(place(cam, {true, 400, 10}, 800, 600).shown) << "x 400 logical is device 800: past the right edge";
    EXPECT_TRUE(place(cam, {true, 399.9, 299.9}, 800, 600).shown) << "the last device pixel";
    EXPECT_FALSE(place(cam, {true, 10, 300}, 800, 600).shown) << "the price plot's bottom edge";
    auto noTick = cam;
    noTick.tick = 0;
    EXPECT_FALSE(place(noTick, {true, 10, 10}, 800, 600).shown);
    auto invalid = cam;
    invalid.valid = false;
    EXPECT_FALSE(place(invalid, {true, 10, 10}, 800, 600).shown);
}

TEST(Crosshair, PriceUsesTheRowTicksDecimalsTheDisplayUnitAndThousandsGroups) {
    EXPECT_EQ(price(87123.46, 0.5), "87,123.5") << "rounded to the row's decimals, not snapped to the row";
    EXPECT_EQ(price(87123.46, 5), "87,123");
    EXPECT_EQ(price(1234567.891, 0.01), "1,234,567.89");
    EXPECT_EQ(price(999.4, 1), "999");
    EXPECT_EQ(price(-1234.5, 0.5), "-1,234.5");
    EXPECT_EQ(price(0.00000504, 1e-8, sentinel::PriceDisplayUnit{6}), "5.04") << "PEPE x1M: the axis' scaled unit";
    EXPECT_EQ(price(0.0000050432, 1e-10, sentinel::PriceDisplayUnit{6}), "5.0432");
    EXPECT_EQ(price(std::numeric_limits<double>::quiet_NaN(), 1), "-");
}

// A close zoom on a low price: the pointer read 0 over a chart at 0.0715.
TEST(Crosshair, AVeryFineStepNeverReadsAPriceAsZero) {
    EXPECT_EQ(price(0.0715, 1e-9), "0.071500000");
    EXPECT_EQ(price(0.0715, 1e-11), "0.07150000000");
    EXPECT_EQ(price(0.07149999412, 1e-11), "0.07149999412");
    EXPECT_EQ(price(0.0715, 1e-13), "0.071500000000") << "twelve decimals at most";
    EXPECT_EQ(price(-1234.5, 1e-10), "-1,234.5000000000");
}

TEST(Crosshair, TimeShowsTheZonesWallClockAtTheTimeframesPrecisionTruncated) {
    const double t = 1766068325987.0; // 2025-12-18 14:32:05.987 UTC
    EXPECT_EQ(time(t, 100), "2025-12-18 14:32:05.9") << "100 ms: tenths, truncated";
    EXPECT_EQ(time(t, 10), "2025-12-18 14:32:05.98");
    EXPECT_EQ(time(t, 1), "2025-12-18 14:32:05.987");
    EXPECT_EQ(time(t, 250), "2025-12-18 14:32:05.98") << "a 250 ms step: hundredths";
    EXPECT_EQ(time(t, 5), "2025-12-18 14:32:05.987") << "a 5 ms step: thousandths";
    EXPECT_EQ(time(t, 1000), "2025-12-18 14:32:05");
    EXPECT_EQ(time(t, 60000), "2025-12-18 14:32");
    EXPECT_EQ(time(t, 3600000), "2025-12-18 14:32");
    EXPECT_EQ(time(t, 86400000), "2025-12-18");
    EXPECT_EQ(time(t, 60000, -5 * 3600), "2025-12-18 09:32") << "UTC-5";
    EXPECT_EQ(time(t, 60000, 5 * 3600 + 45 * 60), "2025-12-18 20:17") << "a 45-minute offset zone";
    EXPECT_EQ(time(1766102399999.0, 1000, 3600), "2025-12-19 00:59:59") << "past midnight in the zone";
    EXPECT_EQ(time(-1.0, 1, 0), "1969-12-31 23:59:59.999") << "before the epoch floors, never rounds toward zero";
    EXPECT_EQ(time(1766068325999.6, 1), "2025-12-18 14:32:05.999") << "a fractional pointer time is floored, not rounded up";
    EXPECT_EQ(time(1766068319999.6, 60000), "2025-12-18 14:31") << "never into the next minute";
    EXPECT_EQ(time(951782400000.0, 86400000), "2000-02-29") << "a leap day";
}

TEST(Crosshair, BadgesStayWhollyInsideTheirRange) {
    EXPECT_DOUBLE_EQ(clampedStart(50, 20, 0, 100), 40);
    EXPECT_DOUBLE_EQ(clampedStart(2, 20, 0, 100), 0) << "the top or left edge";
    EXPECT_DOUBLE_EQ(clampedStart(99, 20, 0, 100), 80) << "the bottom or right edge";
    EXPECT_DOUBLE_EQ(clampedStart(50, 150, 0, 100), 0) << "longer than the range: from its start";
}

TEST(Crosshair, DashesAreWholeDevicePixelsAtEveryRatio) {
    EXPECT_EQ(dashes(1).dashDev, 4);
    EXPECT_EQ(dashes(1).gapDev, 3);
    EXPECT_EQ(dashes(2).dashDev, 8);
    EXPECT_EQ(dashes(1.5).stepDev(), 6 + 5);
    EXPECT_EQ(dashes(0).dashDev, 4) << "an invalid ratio is 1";
    EXPECT_EQ(dashes(1).count(700), 100);
    EXPECT_EQ(dashes(1).count(701), 101) << "a cut last dash";
    EXPECT_EQ(dashes(1).count(0), 0);
}

TEST(Crosshair, ABriefTimeKeepsTheClockAndDropsTheDate) {
    char out[kTextCap];
    const auto brief = [&](double ms, int64_t tf) { return std::string(out, size_t(formatTime(ms, tf, 0, out, true))); };
    const double t = 1766068325987.0; // 2025-12-18 14:32:05.987 UTC
    EXPECT_EQ(brief(t, 60000), "14:32");
    EXPECT_EQ(brief(t, 1000), "14:32:05");
    EXPECT_EQ(brief(t, 100), "14:32:05.9");
    EXPECT_EQ(brief(t, 86400000), "12-18");
}

TEST(Crosshair, TheZoneTableGivesEachInstantItsSegmentsOffsetWithoutACap) {
    ZoneTable table;
    EXPECT_EQ(table.offsetAt(0), 0) << "empty: UTC";
    table.reset(0, 1000);
    table.add(0, -18000);
    table.add(400, -14400);
    table.add(700, -14400); // a relabel keeps the offset: no new segment
    table.add(800, -18000);
    EXPECT_EQ(table.fromMs.size(), 3u);
    EXPECT_EQ(table.offsetAt(-50), -18000) << "before the cover: the first segment";
    EXPECT_EQ(table.offsetAt(399.9), -18000);
    EXPECT_EQ(table.offsetAt(400), -14400) << "a transition instant belongs to the new offset";
    EXPECT_EQ(table.offsetAt(799), -14400);
    EXPECT_EQ(table.offsetAt(5000), -18000) << "after the cover: the last segment";
    EXPECT_TRUE(table.covers(0, 1000));
    EXPECT_FALSE(table.covers(-1, 10));
    // Two hundred years of twice-yearly changes: every one kept.
    table.reset(0, 400000);
    for (int i = 0; i < 400; ++i) table.add(i * 1000, i % 2 ? -14400 : -18000);
    EXPECT_EQ(table.fromMs.size(), 400u);
    EXPECT_EQ(table.offsetAt(398500), -18000);
    EXPECT_EQ(table.offsetAt(399500), -14400) << "the last change still applies";
    const auto capacity = table.fromMs.capacity();
    table.reset(0, 1000);
    EXPECT_EQ(table.fromMs.capacity(), capacity) << "a rebuild keeps the capacity";
    EXPECT_EQ(table.builds, 3u);
}
