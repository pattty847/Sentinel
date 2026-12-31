// The crosshair's vertical guide on the chart as it is wired: a real UnifiedGridRenderer takes
// the pointer, the real candle overlay draws beside it from the same frame, and the guide is
// compared with the wick vertices that overlay wrote. No GPU, network or recording. The
// candles are made up.
#include "../support/FixedDisplayTime.hpp"
#include "UnifiedGridRenderer.h"
#include "chart/core/CandleReadout.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/layers/DrawingLayer.hpp"
#include "drawing/CandleMagnet.hpp"
#include "heatmap/HeatmapChartSettings.hpp"
#include "models/ChartInstrument.hpp"
#include "models/PriceUnits.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/PaneRenderSource.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QCoreApplication>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QImage>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QSGGeometryNode>
#include <gtest/gtest.h>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// Reaches the chart's crosshair layer and frame (UnifiedGridRenderer befriends this name).
struct TradeBubbleRendererTest {
    static chart::CrosshairLayer& crosshair(UnifiedGridRenderer& chart) { return chart.m_layers.crosshair; }
    static const chart::ChartFrame& frame(UnifiedGridRenderer& chart) { return chart.m_frames.producer.frame(); }
};

namespace {
using CandleBar = CandleSeriesBuffer::CandleBar;
constexpr int64_t kMin = 60'000, kT0 = 1'700'000'040'000; // a minute boundary
constexpr double kPointerY = 100.3;

class Overlay : public CandlestickOverlayItem {
public:
    using CandlestickOverlayItem::updatePaintNode;
};

CandleBar bar(int64_t start, int64_t end, double volume) {
    return {start, end, 100, 105, 95, 101, volume, true};
}
// Each candle has its own volume, so the legend's text says which one it read.
std::vector<CandleBar> run(int64_t start, int64_t tf, int count, double firstVolume = 1) {
    std::vector<CandleBar> bars;
    for (int i = 0; i < count; ++i) bars.push_back(bar(start + i * tf, start + (i + 1) * tf, firstVolume + i));
    return bars;
}

struct Scene {
    qint64 clock = 1000;
    QImage target{1, 1, QImage::Format_ARGB32_Premultiplied};
    QQuickRenderControl control;
    QQuickWindow window{&control};
    CandleSeriesBuffer buffer;
    UnifiedGridRenderer chart{window.contentItem()};
    Overlay candles;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    std::unique_ptr<QSGNode> root, guides;
    QString symbol;
    int64_t tf = 0;
    std::vector<CandleBar> bars;
    double pointer = 0;

    Scene() {
        chart.setSize({640, 320});
        chart.setZoomClockForTest([this] { return clock; });
        chart.setCandleBuffer(&buffer);
        chart.view()->readout().setActive(true);
        candles.setParentItem(&chart);
        candles.setSize(chart.size());
        candles.setCandleBuffer(&buffer);
        candles.setMappingProvider(&chart);
        guides.reset(layer().createContainer());
    }
    ~Scene() { candles.setMappingProvider(nullptr); }

    chart::CrosshairLayer& layer() { return TradeBubbleRendererTest::crosshair(chart); }
    chart::CandleReadoutQml& readout() { return chart.view()->readout(); }
    chart_raster::RasterCamera cam() const { return chart.currentFrameContext().raster; }
    double xOf(double timeMs) const { return cam().xDev(timeMs) / cam().dpr; }

    void setDpr(double dpr) {
        auto scaled = QQuickRenderTarget::fromPaintDevice(&target); // never rendered to
        scaled.setDevicePixelRatio(dpr);
        window.setRenderTarget(scaled);
        window.screenChanged(window.screen());
        ASSERT_DOUBLE_EQ(window.effectiveDevicePixelRatio(), dpr);
    }
    void resize(QSizeF size) {
        chart.setSize(size);
        candles.setSize(size);
    }
    void select(const QString& name, int64_t interval, std::vector<CandleBar> next) {
        symbol = name;
        tf = interval;
        bars = std::move(next);
        if (instrument::candlesOnly(name)) buffer.replaceObserved(name, tf, bars);
        else if (!bars.empty()) buffer.applyHistory(name, tf, bars);
        chart.setActiveSymbol(name);
        chart.view()->setTimeframe(tf);
        candles.setSymbol(name);
        candles.setTimeframeMs(tf);
    }
    // A view about `centreMs` with `devicePx` device pixels per interval.
    void columns(double devicePx, int64_t centreMs) {
        const double width = chart.width() * window.effectiveDevicePixelRatio();
        const auto span = int64_t(std::llround(width * double(tf) / devicePx));
        chart.view()->setViewport(centreMs - span / 2, centreMs - span / 2 + span, 50, 150);
        draw();
    }
    // As the chart's settings reach both the renderer and, through QML, the overlay.
    void look(int wickWidth, double fraction, int maxBody = 71) {
        heatmap::HeatmapChartSettings settings;
        settings.candleWickWidth = wickWidth;
        settings.candleBodyFraction = fraction;
        settings.candleMaxBodyPx = maxBody;
        chart.candles()->setCandleAppearance(settings);
        candles.setWickWidth(chart.candles()->candleWickWidth());
        candles.setBodyFraction(chart.candles()->candleBodyFraction());
        candles.setMaxBodyPx(chart.candles()->candleMaxBodyPx());
    }
    void style(int value) {
        chart.candles()->setCandleStyle(value);
        candles.setCandleStyle(value);
    }
    void hover(double x) {
        pointer = x;
        QHoverEvent move(QEvent::HoverMove, QPointF(x, kPointerY), QPointF(x, kPointerY), QPointF(-1, -1));
        QCoreApplication::sendEvent(&chart, &move);
    }
    void hoverPane(const void* pane, double x) {
        pointer = x;
        chart.setPaneCursor(pane, x, true);
    }
    // One frame: the GUI's polish, the frame's camera, the candles and the guides.
    chart::crosshair::TimeReadout draw() {
        control.polishItems();
        window.beforeSynchronizing();
        root.reset(candles.updatePaintNode(root.release(), nullptr));
        const auto& frame = TradeBubbleRendererTest::frame(chart);
        layer().sync(frame);
        chart::LayerNodeContext context{nullptr, guides.get(), text, atlas, false};
        layer().updateNodes(frame, context);
        return chart.paneRenderSource()->crosshairTime;
    }
    const CandleBar* holding(double timeMs) const {
        for (const auto& b : bars)
            if (timeMs >= double(b.timeStartMs) && timeMs < double(b.timeEndMs)) return &b;
        return nullptr;
    }
    // The wick the overlay wrote for a candle, in device px: the one centred in its own interval.
    // Rounding a half-pixel edge can put that centre on the interval's right edge.
    std::optional<std::pair<double, double>> wick(const CandleBar& b) const {
        const double left = xOf(double(b.timeStartMs)), right = xOf(double(b.timeEndMs)), dpr = cam().dpr;
        const QSGGeometry* geometry = static_cast<QSGGeometryNode*>(root->childAtIndex(0))->geometry();
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i + 5 < geometry->vertexCount(); i += 6) {
            const double lo = v[i].x, hi = v[i + 2].x, centre = (lo + hi) / 2;
            if (centre > left + 0.01 && centre <= right + 0.01) return std::pair{lo * dpr, hi * dpr};
        }
        return std::nullopt;
    }
    // The next frame's guide is on the wick of the candle that holds the pointer's time, and the
    // time, the legend, the row and the price all belong to that candle and that pointer.
    void expectOnWick(const char* stage) {
        SCOPED_TRACE(testing::Message() << stage << " x=" << pointer);
        const auto guide = draw();
        const auto camera = cam();
        ASSERT_TRUE(guide.shown);
        const auto* held = holding(camera.timeAtXDev(pointer * camera.dpr));
        ASSERT_TRUE(held) << "the fixture has no candle there";
        const auto drawn = wick(*held);
        ASSERT_TRUE(drawn) << "the overlay drew no wick there";
        EXPECT_EQ(qint64(guide.timeMs), held->timeStartMs);
        if (candle_pixels::axisSnap(camera).x) {
            EXPECT_EQ(guide.xDev, int(std::lround(drawn->first)) + candles.wickWidth() / 2);
        } else {
            EXPECT_EQ(guide.xDev, int(std::floor((drawn->first + drawn->second) / 2)));
        }
        EXPECT_DOUBLE_EQ(guide.x, (guide.xDev + 0.5) / camera.dpr) << "the time badge is centred on the guide";
        EXPECT_EQ(guide.timeframeMs, tf);
        ASSERT_TRUE(readout().hasBar());
        const QString volume = QStringLiteral("Vol %1 %2").arg(chart::candle_readout::formatVolume(held->volume),
                                                              chart::candle_readout::baseUnit(symbol));
        EXPECT_EQ(readout().volume(), volume);
        expectFreeRow();
    }
    void expectFree(const char* stage) {
        SCOPED_TRACE(testing::Message() << stage << " x=" << pointer);
        const auto guide = draw();
        const auto camera = cam();
        ASSERT_TRUE(guide.shown);
        EXPECT_EQ(guide.xDev, int(std::floor(pointer * camera.dpr)));
        EXPECT_DOUBLE_EQ(guide.timeMs, camera.timeAtXDev(pointer * camera.dpr));
        expectFreeRow();
    }
    // The horizontal guide and its price never leave the pointer.
    void expectFreeRow() {
        const auto& drawn = layer().drawn();
        const auto camera = cam();
        if (drawn.timeOnly) return;
        EXPECT_EQ(drawn.yDev, int(std::floor(kPointerY * camera.dpr)));
        EXPECT_DOUBLE_EQ(drawn.price, camera.priceAtYDev(kPointerY * camera.dpr));
    }
};
} // namespace

TEST(CrosshairCandle, AnyPointOfACandlePutsTheGuideOnItsDrawnWick) {
    bool offMidpoint = false;
    for (const double dpr : {1., 1.5, 2.}) {
        Scene s;
        ASSERT_NO_FATAL_FAILURE(s.setDpr(dpr));
        s.select("BTC-USD", kMin, run(kT0, kMin, 900));
        const auto& candle = s.bars[450];
        for (const int column : {3, 4, 7, 16, 41}) {
            for (const int width : {1, 2, 3}) for (const double fraction : {0.3, 0.85, 1.}) {
                SCOPED_TRACE(testing::Message() << "dpr " << dpr << " column " << column << " wick " << width
                                                << " fraction " << fraction);
                s.look(width, fraction);
                s.columns(column, candle.timeStartMs);
                const double left = s.cam().xDev(double(candle.timeStartMs));
                std::optional<int> stands;
                for (const double at : {0.25, column * 0.3, column * 0.5, column - 0.25}) {
                    s.hover((left + at) / dpr);
                    s.expectOnWick("candle");
                    const int now = s.layer().drawn().xDev;
                    EXPECT_EQ(now, stands.value_or(now)) << "one column for the whole candle";
                    stands = now;
                }
                offMidpoint |= *stands != int(std::floor(left + column * 0.5));
            }
        }
    }
    EXPECT_TRUE(offMidpoint) << "the matrix must include a wick beside its interval's midpoint";
}

TEST(CrosshairCandle, ACandleHoldsItsStartAndNotItsEnd) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 200));
    s.columns(16, s.bars[100].timeStartMs);
    const double edge = s.xOf(double(s.bars[100].timeStartMs));
    ASSERT_EQ(edge, std::floor(edge));
    s.hover(edge);
    s.expectOnWick("the shared edge");
    EXPECT_EQ(qint64(s.layer().drawn().timeMs), s.bars[100].timeStartMs);
    s.hover(edge - 0.01);
    s.expectOnWick("just before it");
    EXPECT_EQ(qint64(s.layer().drawn().timeMs), s.bars[99].timeStartMs);
}

TEST(CrosshairCandle, SubSecondCandlesSnapTheSameWay) {
    Scene s;
    s.select("BTC-USD", 100, run(kT0, 100, 400));
    s.columns(8, s.bars[200].timeStartMs);
    for (const double at : {0.1, 0.9}) {
        s.hover(s.xOf(double(s.bars[200].timeStartMs) + at * 100));
        s.expectOnWick("100 ms");
    }
}

// The Dec 21, 2026 extended-hours schedule in 4 h candles: 04:00, 08:00, 09:30, 13:30, 16:00 and
// 20:00 ET. The premarket candles are real although the provider reports no volume for them.
TEST(CrosshairCandle, ShortenedStockCandlesUseTheirOwnEndAndClosuresStayFree) {
    constexpr int64_t half = 1'800'000, tf = 8 * half, start = 1'797'843'600'000;
    constexpr int stops[] = {0, 8, 11, 19, 24, 32};
    std::vector<CandleBar> bars;
    for (int i = 0; i < 5; ++i)
        bars.push_back(bar(start + half * stops[i], start + half * stops[i + 1], i < 2 ? 0 : 1000 + i));
    for (const double dpr : {1., 2.}) for (const double column : {13., 80.}) {
        SCOPED_TRACE(testing::Message() << "dpr " << dpr << " column " << column);
        Scene s;
        ASSERT_NO_FATAL_FAILURE(s.setDpr(dpr));
        s.select("EQ:AAPL", tf, bars);
        s.columns(column, start + 18 * half);
        for (const auto& b : bars) for (const double at : {0.1, 0.5, 0.9}) {
            s.hover(s.xOf(double(b.timeStartMs) + at * double(b.timeEndMs - b.timeStartMs)));
            s.expectOnWick("segment");
        }
        s.hover(s.xOf(double(start + 34 * half))); // 21:00
        s.expectFree("closed");
        EXPECT_FALSE(s.readout().hasBar());
    }
}

namespace {
struct Ohlc { double open, high, low, close; };
// One 15 m candle in the middle of the plot with the pointer on it: the legend's prices.
QString hoveredPrices(Scene& s, const QString& symbol, const Ohlc& p) {
    constexpr int64_t quarter = 900'000, open = 1'798'468'200'000; // 09:30 ET
    s.select(symbol, quarter, {{open, open + quarter, p.open, p.high, p.low, p.close, 7, true}});
    const double pad = p.high - p.low;
    s.chart.view()->setViewport(open - 20 * quarter, open + 20 * quarter, p.low - pad, p.high + pad);
    s.draw();
    s.hover(s.xOf(double(open) + 0.5 * double(quarter)));
    s.expectOnWick("the only candle");
    return s.readout().prices();
}
// A heatmap whose rows are `units` cents: the chart's camera then has a supplied tick.
void supplyTick(Scene& s, int64_t units) {
    const auto name = s.symbol.toStdString();
    heatmap::ManualTickMemory memory;
    ASSERT_TRUE(memory.set(name, s.tf, units));
    s.chart.setHeatmapTickMemory(memory);
    auto spans = std::make_shared<heatmap::SpanSet>();
    spans->symbol = name;
    spans->tfMs = s.tf;
    spans->priceScale = 100;
    spans->priceScaleKnown = true;
    spans->resolution = {s.tf, 100, {{s.bars[0].timeStartMs, {{"test", heatmap::BucketState::Present,
                                                              {units}, units, {{0, 100'000'000}}}}}}};
    const auto* view = s.chart.getViewState();
    s.chart.gpuHeatmapLayer()->chooseTickForTest(spans, {},
        {double(view->getVisibleTimeStart()), double(view->getVisibleTimeEnd()),
         view->getMinPrice(), view->getMaxPrice()});
    s.draw();
    ASSERT_TRUE(s.cam().tickSupplied);
    ASSERT_DOUBLE_EQ(s.cam().tick, double(units) / 100);
}
constexpr Ohlc kThousands{1344.53, 1346.21, 1343.08, 1345.67};
constexpr Ohlc kHundredThousands{711'000.25, 713'000.75, 710'999.99, 712'345.67};
} // namespace

// Nothing supplies a stock's price tick. The last-price badge beside the legend reads to the
// cent or finer (PriceBadges in test_ChartLayers.cpp), so the four prices do too.
TEST(CrosshairCandle, AStockCandleReadsToTheCentOrFiner) {
    struct Case { const char* name; Ohlc prices; const char* text; };
    for (const auto& c : {
             Case{"thousands", kThousands, "O 1,344.53 H 1,346.21 L 1,343.08 C 1,345.67"},
             Case{"no change", {1345.67, 1346.2, 1345.1, 1345.67}, "O 1,345.67 H 1,346.20 L 1,345.10 C 1,345.67"},
             Case{"hundred thousands", kHundredThousands, "O 711,000.25 H 713,000.75 L 710,999.99 C 712,345.67"},
             Case{"hundreds", {345.1, 346.25, 344.9, 345.67}, "O 345.10 H 346.25 L 344.90 C 345.67"},
             Case{"tens", {12.301, 12.4, 12.25, 12.345}, "O 12.301 H 12.400 L 12.250 C 12.345"},
             Case{"under a dollar", {0.1239, 0.12455, 0.1231, 0.12441}, "O 0.12390 H 0.12455 L 0.12310 C 0.12441"},
             Case{"a small rise", {10, 10.0006, 10, 10.0006}, "O 10.0000 H 10.0006 L 10.0000 C 10.0006"},
             Case{"a small fall", {0.120004, 0.120004, 0.119996, 0.119996},
                  "O 0.120004 H 0.120004 L 0.119996 C 0.119996"}}) {
        SCOPED_TRACE(c.name);
        Scene s;
        EXPECT_EQ(hoveredPrices(s, "EQ:X", c.prices).toStdString(), c.text);
        EXPECT_FALSE(s.cam().tickSupplied);
    }
}

TEST(CrosshairCandle, ASuppliedTickAPairAndAScaledPriceKeepTheirOwnDigits) {
    {
        SCOPED_TRACE("a supplied tick");
        Scene s;
        hoveredPrices(s, "EQ:X", kHundredThousands);
        ASSERT_NO_FATAL_FAILURE(supplyTick(s, 10'000)); // under the still pointer
        EXPECT_EQ(s.readout().prices().toStdString(), "O 711,000 H 713,001 L 711,000 C 712,346");
    }
    for (const auto& [prices, text] : {std::pair{kThousands, "O 1,344.5 H 1,346.2 L 1,343.1 C 1,345.7"},
                                       {kHundredThousands, "O 711,000 H 713,001 L 711,000 C 712,346"}}) {
        SCOPED_TRACE("a pair without a tick");
        Scene s;
        EXPECT_EQ(hoveredPrices(s, "BTC-USD", prices).toStdString(), text);
        EXPECT_FALSE(s.cam().tickSupplied);
    }
    PriceUnits::instance().clearForTest();
    for (const char* symbol : {"PEPE-USD", "EQ:X"}) {
        SCOPED_TRACE(symbol);
        PriceUnits::instance().observe(symbol, 0.00504);
        Scene s;
        EXPECT_EQ(hoveredPrices(s, symbol, {0.005, 0.0051, 0.0049, 0.00504}).toStdString(),
                  "O 5.0000 H 5.1000 L 4.9000 C 5.0400");
    }
    PriceUnits::instance().clearForTest();
}

// Calendar candles across New York's clock changes. Their lengths differ from the nominal
// interval, and the badge names the day each one started.
TEST(CrosshairCandle, CalendarCandlesAcrossClockChangesNameTheDayTheyStarted) {
    constexpr int64_t day = 86'400'000, hour = 3'600'000;
    ASSERT_TRUE(DisplayTime::instance().setZone("America/New_York"));
    const auto badge = [](Scene& s) {
        const auto guide = s.draw();
        char text[chart::crosshair::kTextCap];
        const int n = chart::crosshair::formatTime(guide.timeMs, guide.timeframeMs, guide.offsetSeconds, text);
        return std::string(text, size_t(n));
    };
    {
        constexpr int64_t before = 1'772'427'600'000, after = before + 7 * day - hour; // Mon Mar 2 and Mar 9, 2026
        Scene s;
        s.select("EQ:AAPL", 7 * day, {bar(before, after, 5), bar(after, after + 7 * day, 6)});
        s.columns(100, after);
        s.hover(s.xOf(double(after)) - 1);
        s.expectOnWick("the 167 h week");
        EXPECT_EQ(badge(s), "2026-03-02");
        s.hover(s.xOf(double(after)) + 1);
        s.expectOnWick("the week after it");
        EXPECT_EQ(badge(s), "2026-03-09");
    }
    {
        // Zoomed inside November: the candle's start and the change are both left of the view.
        constexpr int64_t november = 1'793'505'600'000;
        Scene s;
        s.select("EQ:AAPL", 30 * day, {bar(november, november + 30 * day + hour, 7)});
        s.chart.view()->setViewport(november + 13 * day, november + 18 * day, 50, 150);
        s.draw();
        s.hover(100);
        s.expectOnWick("one month wider than the view");
        EXPECT_EQ(badge(s), "2026-11-01") << "midnight in daylight time, not 23:00 the day before";
    }
}

TEST(CrosshairCandle, WithoutARealCandleTheGuideStaysOnThePointer) {
    Scene s;
    auto first = run(kT0, kMin, 100);
    first.erase(first.begin() + 50); // fetched and empty: the overlay carries a flat bar there
    first[59] = {kT0 + 60 * kMin, kT0 + 61 * kMin, 101, 101, 101, 101, 0, true}; // the carry, delivered
    s.select("BTC-USD", kMin, first);
    const auto second = run(kT0 + 110 * kMin, kMin, 30, 500); // 100 to 109 were never fetched
    s.buffer.applyHistory(s.symbol, kMin, second);
    s.bars.insert(s.bars.end(), second.begin(), second.end());
    s.columns(5, kT0 + 90 * kMin);
    const auto at = [&](int minute, double part) { s.hover(s.xOf(double(kT0) + (minute + part) * double(kMin))); };
    for (const double part : {0.1, 0.9}) {
        for (const int real : {49, 51, 59, 61, 99, 110}) { at(real, part); s.expectOnWick("beside a hole"); }
        at(50, part);
        s.expectFree("a quiet minute");
        EXPECT_FALSE(s.readout().hasBar());
        at(60, part);
        s.expectFree("a delivered quiet minute");
        at(104, part);
        s.expectFree("unknown time");
        EXPECT_FALSE(s.readout().hasBar());
        at(142, part);
        s.expectFree("after the newest candle");
    }
}

TEST(CrosshairCandle, CandlesWithoutAWickOfTheirOwnLeaveTheGuideFree) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 3000));
    s.columns(16, s.bars[1500].timeStartMs);
    s.hover(323.2);
    s.expectOnWick("candles");
    s.style(1);
    s.expectOnWick("hollow candles");
    s.style(2);
    s.expectFree("a line");
    s.style(0);
    s.chart.layers()->setCandlesVisible(false);
    s.expectFree("candles off");
    s.chart.layers()->setCandlesVisible(true);
    s.expectOnWick("candles on again");
    s.columns(0.4, s.bars[1500].timeStartMs);
    ASSERT_LT(s.cam().colPxF, 1);
    s.expectFree("several candles in one pixel");
}

TEST(CrosshairCandle, AWickOutsideThePlotLeavesTheGuideFree) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 200));
    const double column = 40;
    const auto& cut = s.bars[100];
    // The view starts three quarters into the candle: its last 10 px show, its wick does not.
    s.columns(column, cut.timeStartMs + int64_t((0.75 + 320 / column) * kMin));
    ASSERT_NEAR(s.xOf(double(cut.timeStartMs)), -30, 1);
    s.hover(4);
    s.expectFree("cut by the left edge");
    EXPECT_TRUE(s.readout().hasBar()) << "the legend still reads the visible part";
    s.hover(15);
    s.expectOnWick("the next one is whole");
}

// Zoomed out past one column per logical pixel, columns rest at a fraction of a pixel: 15 m at
// 1.6 device px here. A centre a hundredth of a pixel left of a column belongs left of it. The
// first view and candle time come from a review of the AAPL Dec 28, 2026 chart.
TEST(CrosshairCandle, AFractionalWickCentreIsNeverRoundedIntoTheNextColumn) {
    constexpr int64_t quarter = 900'000, open = 1'798'468'200'000, span = 1'381'500'000; // 09:30 ET
    Scene s;
    ASSERT_NO_FATAL_FAILURE(s.setDpr(2));
    s.resize({1228, 573});
    s.select("EQ:AAPL", quarter, run(open, quarter, 1700));
    const auto view = [&](int64_t start) {
        s.chart.view()->setViewport(start, start + span, 50, 150);
        s.draw();
        ASSERT_NEAR(s.cam().colPxF, 1.6, 1e-9);
        ASSERT_FALSE(candle_pixels::axisSnap(s.cam()).x);
    };
    const auto centre = [&](const CandleBar& b) { return s.cam().xDev(double(b.timeStartMs) + double(quarter) / 2); };
    ASSERT_NO_FATAL_FAILURE(view(1'798'468'656'000));
    ASSERT_NEAR(centre(s.bars[0]), -0.01067, 1e-4);
    s.hover(0);
    s.expectFree("the centre is left of the plot"); // 09:37:36, not 09:30
    // Five candles are eight columns, so the same fraction recurs inside the plot.
    ASSERT_NEAR(centre(s.bars[500]), 799.98933, 1e-4);
    s.hover(centre(s.bars[500]) / 2);
    s.expectOnWick("inside");
    EXPECT_EQ(s.layer().drawn().xDev, 799);
    // The mirror image: a hundredth of a pixel inside the right edge is still the last column.
    const auto& last = s.bars[1560];
    ASSERT_NO_FATAL_FAILURE(view(last.timeStartMs + quarter / 2 - 1'381'494'375));
    ASSERT_NEAR(centre(last), 2455.99, 1e-4);
    s.hover(1227.9);
    s.expectOnWick("the last column");
    EXPECT_EQ(s.layer().drawn().xDev, 2455);
    // And a hundredth beyond it is outside.
    ASSERT_NO_FATAL_FAILURE(view(last.timeStartMs + quarter / 2 - 1'381'505'625));
    ASSERT_NEAR(centre(last), 2456.01, 1e-4);
    s.hover(1227.9);
    s.expectFree("the centre is right of the plot");
}

TEST(CrosshairCandle, TheGuidesColumnIsTheDrawnWicksOwn) {
    using candle_pixels::Span;
    using candle_pixels::wickColumn;
    // Whole pixels: body edges in device px, and the column for wicks of 1, 2 and 3 px.
    struct Case { double lo, hi; int columns[3]; };
    for (const double dpr : {1., 1.5, 2.}) for (const auto& c : {Case{10, 16, {13, 13, 13}}, Case{10, 17, {13, 14, 13}},
             Case{2000, 2006, {2003, 2003, 2003}}, Case{-1, 1, {0, 0, 0}}, Case{-4, 2, {-1, -1, -1}}, Case{-1, 0, {-1, 0, -1}}}) {
        const Span body{float(c.lo / dpr), float(c.hi / dpr)};
        for (const int width : {1, 2, 3}) {
            SCOPED_TRACE(testing::Message() << "dpr " << dpr << " body " << c.lo << ".." << c.hi << " wick " << width);
            const auto drawn = candle_pixels::wick(body, width, dpr, true);
            const int column = wickColumn(body, width, dpr, true);
            EXPECT_GE(column + 1e-3, drawn.lo * dpr);
            EXPECT_LE(column + 1 - 1e-3, drawn.hi * dpr) << "wholly on the wick";
            if (dpr == 1) EXPECT_EQ(column, c.columns[width - 1]); // elsewhere a float edge may round to either side
        }
    }
    // Fractions: the centre alone decides, whatever the width.
    for (const double dpr : {1., 1.5, 2.}) for (const int width : {1, 2, 3})
        for (const auto& [centre, column] : {std::pair{-0.01, -1}, {0.01, 0}, {0.99, 0}, {99.99, 99}, {100.01, 100},
                                             {2455.99, 2455}, {2456.01, 2456}}) {
            SCOPED_TRACE(testing::Message() << "dpr " << dpr << " centre " << centre << " wick " << width);
            const Span body{float((centre - 2) / dpr), float((centre + 2) / dpr)};
            EXPECT_EQ(wickColumn(body, width, dpr, false), column);
        }
}

TEST(CrosshairCandle, AShortStockCandleBelowOnePixelIsAmbiguous) {
    constexpr int64_t half = 1'800'000, tf = 8 * half, start = 1'797'843'600'000;
    Scene s;
    s.select("EQ:AAPL", tf, {bar(start, start + 8 * half, 1), bar(start + 8 * half, start + 11 * half, 2),
                             bar(start + 11 * half, start + 19 * half, 3)});
    s.columns(2, start + 8 * half);
    s.hover(s.xOf(double(start + 4 * half)));
    s.expectOnWick("two pixels");
    s.hover(s.xOf(double(start + 9 * half)));
    s.expectFree("three quarters of a pixel");
}

TEST(CrosshairCandle, ALowerPaneShowsTheSameGuideAndCandle) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 200));
    s.columns(21, s.bars[100].timeStartMs);
    const int volume = 0, cvd = 0; // two panes, told apart by address
    for (const double at : {0.1, 0.5, 0.95}) {
        const double x = s.xOf(double(s.bars[100].timeStartMs) + at * double(kMin));
        s.hover(x);
        s.expectOnWick("price");
        const auto price = s.draw();
        for (const void* pane : {static_cast<const void*>(&volume), static_cast<const void*>(&cvd)}) {
            s.hoverPane(pane, x);
            s.expectOnWick("pane");
            EXPECT_TRUE(s.layer().drawn().timeOnly);
            EXPECT_EQ(s.draw(), price) << "one cursor for the chart";
        }
    }
}

TEST(CrosshairCandle, AStillPointerFollowsTheDrawnCandlesThroughCameraMoves) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 900));
    s.columns(16, s.bars[450].timeStartMs);
    s.hover(323.2);
    s.expectOnWick("rest");
    auto* view = s.chart.view();
    view->beginPanAt(320, 160);
    for (const int x : {323, 331, 353}) {
        view->updatePanAt(x, 160);
        s.expectOnWick("dragging");
    }
    view->endPanAt();
    s.expectOnWick("released");
    view->zoomClicks(1, 100, 160, true, false);
    for (int i = 0; i < 4; ++i) {
        s.clock += 25;
        s.chart.polish(); // no event loop here to ask for the glide's next frame
        s.expectOnWick("gliding");
    }
    EXPECT_FALSE(candle_pixels::axisSnap(s.cam()).x) << "the case must include a moving camera";
    s.clock += 1000;
    s.chart.polish();
    s.expectOnWick("landed");
    EXPECT_TRUE(candle_pixels::axisSnap(s.cam()).x);
    // Following live anchors the drawn columns at the right edge without a new window.
    for (int x = 300; x < 320; ++x) {
        const auto start = s.bars[430].timeStartMs;
        view->setViewport(start, start + 39 * kMin, 50, 150);
        s.chart.getViewState()->setRasterAnchor(0.5, 0.5);
        s.hover(x + 0.2);
        s.draw();
        s.chart.getViewState()->setRasterAnchor(1, 0.5);
        s.expectOnWick("re-anchored");
    }
}

TEST(CrosshairCandle, AStillPointerFollowsNewCandlesSymbolsIntervalsAndLooks) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 100));
    s.columns(16, s.bars.back().timeEndMs);
    s.hover(s.xOf(double(s.bars.back().timeEndMs) + 0.8 * double(kMin)));
    s.expectFree("no candle yet");
    auto fresh = bar(s.bars.back().timeEndMs, s.bars.back().timeEndMs + kMin, 777);
    s.buffer.applyUpdate(s.symbol, kMin, fresh, 1, false);
    s.bars.push_back(fresh);
    s.expectOnWick("the candle arrived");
    s.look(3, 0.3, 9);
    s.expectOnWick("another width");
    s.look(1, 1, 120);
    s.expectOnWick("and back");
    s.select("ETH-USD", kMin, run(kT0 + 40 * kMin, kMin, 200, 3000));
    s.expectOnWick("another symbol");
    s.select("ETH-USD", 5 * kMin, run(kT0 / (5 * kMin) * 5 * kMin - 500 * 5 * kMin, 5 * kMin, 1000, 9000));
    s.expectOnWick("another interval");
    s.select("SOL-USD", 5 * kMin, {});
    s.expectFree("a symbol without candles");
    EXPECT_FALSE(s.readout().hasBar());
}

TEST(CrosshairCandle, AStillPointerFollowsAMoveToAnotherPixelRatio) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 900));
    // 17.6 px columns draw at 18 px on one screen and 35 half pixels on the other.
    s.columns(17.6, s.bars[450].timeStartMs);
    for (const double x : {40.2, 323.2, 611.7}) {
        SCOPED_TRACE(x);
        s.hover(x);
        for (const double dpr : {2., 1., 1.5, 1.}) {
            ASSERT_NO_FATAL_FAILURE(s.setDpr(dpr));
            s.draw();
            QCoreApplication::processEvents(); // the frame's notice that the surface changed
            s.expectOnWick("moved");
        }
    }
}

TEST(CrosshairCandle, AFootprintSpineTakesTheGuideAndUncoveredCandlesKeepTheirBody) {
    Scene s;
    s.select("BTC-USD", kMin, run(kT0, kMin, 200));
    s.columns(40, s.bars[100].timeStartMs);
    s.chart.layers()->setFootprintEnabled(true);
    s.chart.layers()->setFootprintCandle("spine");
    const auto cover = [&](const CandleBar& b) {
        auto& coverage = s.chart.footprintPresentation()->coverage;
        coverage.tick = s.cam().tick;
        coverage.tickSupplied = s.cam().tickSupplied;
        coverage.timeframeMs = kMin;
        coverage.barCount = 1;
        coverage.bars[0] = {double(b.timeStartMs), double(b.timeEndMs), b.low, b.high};
        ++coverage.revision;
    };
    cover(s.bars[100]);
    const double left = s.xOf(double(s.bars[100].timeStartMs));
    for (const int width : {1, 2, 3}) for (const double at : {0.5, 20., 39.5}) {
        SCOPED_TRACE(width);
        s.look(width, 0.85);
        s.hover(left + at);
        s.expectOnWick("spine");
        EXPECT_EQ(s.layer().drawn().xDev, int(left) + 5) << "the spine's centre, 10 px in from the column's left";
        s.hover(left + 40 + at);
        s.expectOnWick("no footprint for this one");
    }
    s.style(2);
    s.hover(left + 30);
    s.expectOnWick("a covered line chart draws candles");
    s.chart.layers()->setFootprintCandle("full");
    s.expectFree("a line under the footprint");
}

// Positions there count executions. The guide stays on the pointer and reads the exchange time.
TEST(CrosshairCandle, AnExecutionAxisKeepsItsFreeGuideAndExchangeTime) {
    Scene s;
    constexpr int64_t step = 100'000, clock = 1'797'552'000'000;
    auto bars = run(0, step, 200);
    for (size_t i = 0; i < bars.size(); ++i) bars[i].exchangeMs = clock + int64_t(i) * 1234;
    s.select("TICK:BTC-USD", step, bars);
    s.columns(16, 100 * step);
    for (const double at : {0.1, 0.5, 0.9}) {
        s.hover(s.xOf((100 + at) * double(step)));
        const auto guide = s.draw();
        ASSERT_TRUE(guide.shown);
        EXPECT_EQ(guide.xDev, int(std::floor(s.pointer * s.cam().dpr)));
        EXPECT_EQ(qint64(guide.timeMs), bars[100].exchangeMs);
        EXPECT_EQ(guide.timeframeMs, 1);
        s.expectFreeRow();
    }
}

namespace {
// Drawings over candles `columnPx` wide, $2 per 10 px, $160 at the top; kT0's candle is the first.
TimeAxisMapping drawingMap(double columnPx, double dpr = 1) {
    TimeAxisMapping m;
    m.valid = true;
    m.dpr = dpr;
    m.drawRect = {0, 0, 800, 600};
    m.srcRect = {0, 0, 800 / columnPx, 60};
    m.cellW = columnPx;
    m.tickSize = 2;
    m.appendMs = kMin;
    m.dataStartMs = kT0;
    m.dataMaxPrice = 160;
    return m;
}
// The lowest pixel the layer inks.
double inkBottom(chart::DrawingLayer& layer, const chart::ChartFrame& frame) {
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    std::unique_ptr<QSGNode> node(layer.createContainer());
    if (!node) return -1;
    chart::LayerNodeContext context{nullptr, nullptr, text, atlas, false};
    layer.updateNodes(frame, context);
    const auto* geometry = static_cast<QSGGeometryNode*>(node.get())->geometry();
    const auto* v = geometry->vertexDataAsColoredPoint2D();
    double bottom = -1;
    for (int i = 0; i < geometry->vertexCount(); ++i)
        if (v[i].a) bottom = std::max(bottom, double(v[i].y));
    layer.onRootRebuilt();
    return bottom;
}
} // namespace

// The three below use nothing the pointer magnet added, so they also build before it.
TEST(DrawingOnCandles, AWideCandleOffersItsPricesAcrossItsWholeWidth) {
    const CandleBar wide = bar(kT0 + kMin, kT0 + 2 * kMin, 1); // 200 to 400 px, its high at 275 px
    for (const double dpr : {1., 2.}) {
        SCOPED_TRACE(dpr);
        const auto map = drawingMap(200, dpr);
        for (const double x : {205., 300., 395.}) {
            SCOPED_TRACE(x);
            const auto near = chart::candleTarget(chart::drawingWorld(map, {x, 265.5}), map, wide);
            ASSERT_TRUE(near) << "9.5 px above the high";
            EXPECT_EQ(near->x(), double(kT0 + kMin) + kMin * .5);
            EXPECT_EQ(near->y(), 105);
            EXPECT_FALSE(chart::candleTarget(chart::drawingWorld(map, {x, 265.4}), map, wide)) << "9.6 px above it";
        }
        EXPECT_FALSE(chart::candleTarget(chart::drawingWorld(map, {195, 275}), map, wide)) << "the neighbour's side";
        EXPECT_FALSE(chart::candleTarget(chart::drawingWorld(map, {405, 275}), map, wide));
    }
}

TEST(DrawingOnCandles, NoRangeInksALineBelowItsBody) {
    chart::ChartFrame frame;
    frame.context.itemBounds = {0, 0, 800, 600};
    frame.context.mapping = drawingMap(200);
    chart::RangeStats stats;
    stats.fromMs = kT0;
    stats.toMs = kT0 + 3 * kMin;
    stats.traded = 3;
    const auto start = chart::drawingWorld(frame.context.mapping, {100, 200});
    const auto end = chart::drawingWorld(frame.context.mapping, {500, 400});

    chart::DrawingLayer placed;
    placed.mailbox.select("BTC-USD");
    ASSERT_TRUE(placed.mailbox.placeRange(start, end));
    placed.mailbox.ranges[placed.mailbox.active->front().id] = stats;
    EXPECT_NEAR(inkBottom(placed, frame), 400, 1) << "its own border is the last line";
    ASSERT_TRUE(placed.mailbox.edit(placed.mailbox.active->front().id));
    EXPECT_NEAR(inkBottom(placed, frame), 405, 1) << "selected: the two lower handles, 5 px each";

    chart::DrawingLayer live;
    live.mailbox.select("BTC-USD");
    live.mailbox.ruler = chart::DrawingMailbox::Ruler{start, {500, 400}, stats};
    EXPECT_NEAR(inkBottom(live, frame), 400, 1);
}

TEST(DrawingOnCandles, StackedHandlesOfARangeMoveOneEndOnly) {
    const double first = double(kT0) + kMin * .5, second = first + kMin;
    struct Case { const char* name; QPointF a, z; };
    for (const auto& c : {Case{"one candle", {first, 95}, {first, 105}}, Case{"one price", {first, 100}, {second, 100}}})
        for (const bool start : {true, false}) {
            SCOPED_TRACE(testing::Message() << c.name << (start ? ", its start" : ", its end"));
            chart::DrawingMailbox box;
            box.select("BTC-USD");
            box.camera = drawingMap(200);
            ASSERT_TRUE(box.placeRange(c.a, c.z));
            ASSERT_TRUE(box.edit(box.active->front().id));
            const auto handle = chart::projectDrawing(box.camera, start ? c.a : c.z);
            ASSERT_TRUE(box.startDrag(handle));
            box.dragTo(handle + QPointF(200, 40));
            box.endDrag(false);
            const auto still = start ? box.draft->z : box.draft->a, fixed = start ? c.z : c.a;
            EXPECT_EQ(still.x(), fixed.x());
            EXPECT_EQ(still.y(), fixed.y());
            const auto moved = chart::projectDrawing(box.camera, start ? box.draft->a : box.draft->z);
            EXPECT_NEAR(moved.x(), handle.x() + 200, 1e-3);
            EXPECT_NEAR(moved.y(), handle.y() + 40, 1e-6);
        }
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
