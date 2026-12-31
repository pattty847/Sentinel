// A daily stock chart as it is wired: a real UnifiedGridRenderer, the real candle overlay and Volume
// bars drawn beside it from the same frame, the time axis labels, the pointer and the Agent API. No
// GPU, network or recording. The candles are made up; the dates and holidays are New York's.
//
// Everything here goes through interfaces that existed before weekends could be skipped, so the file
// also builds against that chart and fails there.
#include "../support/FixedDisplayTime.hpp"
#include "UnifiedGridRenderer.h"
#include "chart/feeds/VolumeFeed.hpp"
#include "chart/layers/VolumeBarLayer.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "models/TimeAxisModel.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/PaneRenderSource.hpp"
#include <QCoreApplication>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QImage>
#include <QJsonObject>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QSGGeometryNode>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <vector>

// Reaches the chart's crosshair layer and frame (UnifiedGridRenderer befriends this name).
struct TradeBubbleRendererTest {
    static chart::CrosshairLayer& crosshair(UnifiedGridRenderer& chart) { return chart.m_layers.crosshair; }
    static const chart::ChartFrame& frame(UnifiedGridRenderer& chart) { return chart.m_frames.producer.frame(); }
};

namespace {
using CandleBar = CandleSeriesBuffer::CandleBar;
constexpr int64_t kHour = 3'600'000, kDay = 24 * kHour;
const QString kStock = QStringLiteral("EQ:AAPL");

const QTimeZone& newYorkZone() {
    static const QTimeZone zone("America/New_York");
    return zone;
}
int64_t newYork(QDate date, int hour = 0) { return QDateTime(date, QTime(hour, 0), newYorkZone()).toMSecsSinceEpoch(); }
QDate dateOf(double ms) { return QDateTime::fromMSecsSinceEpoch(qint64(ms), newYorkZone()).date(); }
bool weekend(QDate date) { return date.dayOfWeek() > 5; }
QDate plusWeekdays(QDate date, int days) {
    while (days > 0) {
        date = date.addDays(1);
        days -= !weekend(date);
    }
    return date;
}
// Every weekday of [from, to] but Thanksgiving and Christmas 2026.
std::vector<CandleBar> daily(QDate from, QDate to) {
    const std::set<QDate> closed{{2026, 11, 26}, {2026, 12, 25}};
    std::vector<CandleBar> bars;
    double volume = 1000;
    for (auto date = from; date <= to; date = date.addDays(1))
        if (!weekend(date) && !closed.contains(date))
            bars.push_back({newYork(date), newYork(date.addDays(1)), 100, 105, 95, 101, volume++, true});
    return bars;
}

class Overlay : public CandlestickOverlayItem {
public:
    using CandlestickOverlayItem::updatePaintNode;
};

struct Scene {
    qint64 clock = 1000;
    QImage target{1, 1, QImage::Format_ARGB32_Premultiplied};
    QQuickRenderControl control;
    QQuickWindow window{&control};
    CandleSeriesBuffer buffer;
    UnifiedGridRenderer chart{window.contentItem()};
    Overlay candles;
    TimeAxisModel labels;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    std::unique_ptr<QSGNode> root, guides;
    std::vector<CandleBar> bars;

    explicit Scene(double dpr = 1, QSizeF size = {640, 320}) {
        chart.setSize(size);
        chart.setZoomClockForTest([this] { return clock; });
        chart.setCandleBuffer(&buffer);
        chart.view()->readout().setActive(true);
        candles.setParentItem(&chart);
        candles.setSize(size);
        candles.setCandleBuffer(&buffer);
        candles.setMappingProvider(&chart);
        guides.reset(layer().createContainer());
        labels.setTarget(&chart);
        auto scaled = QQuickRenderTarget::fromPaintDevice(&target); // never rendered to
        scaled.setDevicePixelRatio(dpr);
        window.setRenderTarget(scaled);
        window.screenChanged(window.screen());
        EXPECT_DOUBLE_EQ(window.effectiveDevicePixelRatio(), dpr);
    }
    ~Scene() { candles.setMappingProvider(nullptr); }

    chart::CrosshairLayer& layer() { return TradeBubbleRendererTest::crosshair(chart); }
    TimeAxisMapping mapping() const { return chart.currentTimeAxisMapping(); }
    double dpr() const { return mapping().dpr; }
    double xOf(double timeMs) const { return mapping().timeToScreenX(timeMs); }
    double column() const { return mapping().cellW; }
    bool skipsWeekends() { return chart.view()->property("skipsWeekends").toBool(); }

    void select(const QString& symbol, int64_t tf, std::vector<CandleBar> next) {
        bars = std::move(next);
        if (symbol.startsWith("EQ:")) buffer.replaceObserved(symbol, tf, bars);
        else if (!bars.empty()) buffer.applyHistory(symbol, tf, bars);
        chart.setActiveSymbol(symbol);
        chart.view()->setTimeframe(tf);
        candles.setSymbol(symbol);
        candles.setTimeframeMs(tf);
    }
    // `days` weekday columns from midnight of `from`.
    void show(QDate from, int days) {
        chart.view()->setViewport(newYork(from), newYork(plusWeekdays(from, days)), 50, 150);
        draw();
    }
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
    void hover(double x) {
        QHoverEvent move(QEvent::HoverMove, QPointF(x, 100), QPointF(x, 100), QPointF(-1, -1));
        QCoreApplication::sendEvent(&chart, &move);
    }
    // The left and right edges of what one geometry node drew, six vertices to a quad, device px.
    std::vector<std::pair<double, double>> quads(const QSGNode* node) const {
        const auto* geometry = static_cast<const QSGGeometryNode*>(node)->geometry();
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        std::vector<std::pair<double, double>> out;
        for (int i = 0; i + 5 < geometry->vertexCount(); i += 6)
            if (v[i].x != v[i + 2].x) out.emplace_back(v[i].x * dpr(), v[i + 2].x * dpr());
        std::sort(out.begin(), out.end());
        return out;
    }
    std::vector<std::pair<double, double>> wicks() const { return quads(root->childAtIndex(0)); }
    std::vector<CandleBar> inView() const {
        const auto m = mapping();
        std::vector<CandleBar> out;
        for (const auto& b : bars)
            if (xOf(double(b.timeEndMs)) > 0.001 && xOf(double(b.timeStartMs)) < m.drawRect.right() - 0.001) out.push_back(b);
        return out;
    }
    QJsonObject viewport() { return AgentApi::viewportJson(chart.agentPort().snapshot())["data"].toObject(); }
    std::pair<qint64, qint64> dates() const { return {chart.view()->getVisibleTimeStart(), chart.view()->getVisibleTimeEnd()}; }
    // What the time badge says.
    static std::string badge(const chart::crosshair::TimeReadout& guide) {
        char out[chart::crosshair::kTextCap];
        const int n = chart::crosshair::formatTime(guide.timeMs, guide.precisionMs(), guide.offsetSeconds, out);
        return {out, size_t(n)};
    }
    // Consecutive candles stand one column apart, and one more for each empty weekday between them.
    void expectWeekdayColumns(const char* stage) {
        SCOPED_TRACE(stage);
        const auto shown = inView();
        const auto drawn = wicks();
        ASSERT_GT(shown.size(), 3u);
        ASSERT_EQ(drawn.size(), shown.size()) << "every candle in the window has its wick";
        for (size_t i = 1; i < shown.size(); ++i) {
            int columns = 0;
            for (auto d = dateOf(double(shown[i - 1].timeStartMs)); d < dateOf(double(shown[i].timeStartMs)); d = d.addDays(1))
                columns += !weekend(d);
            EXPECT_NEAR(drawn[i].first - drawn[i - 1].first, columns * column() * dpr(), 0.01)
                << dateOf(double(shown[i].timeStartMs)).toString(Qt::ISODate).toStdString();
        }
    }
};
} // namespace

TEST(DailyStockAxis, CandlesSkipWeekendsKeepHolidaysAndIgnoreClockChanges) {
    for (const double dpr : {1., 2.}) {
        Scene s(dpr);
        s.select(kStock, kDay, daily({2026, 1, 2}, {2026, 12, 30}));
        s.show({2026, 12, 7}, 20); // Christmas
        s.expectWeekdayColumns("December");
        const double friday = s.xOf(double(newYork({2026, 12, 18}))), monday = s.xOf(double(newYork({2026, 12, 21})));
        EXPECT_NEAR(monday - friday, s.column(), 1e-6);
        EXPECT_NEAR(s.xOf(double(newYork({2026, 12, 28}))) - s.xOf(double(newYork({2026, 12, 24}))), 2 * s.column(), 1e-6);
        s.show({2026, 11, 16}, 16); // Thanksgiving
        s.expectWeekdayColumns("November");
        s.show({2026, 10, 26}, 10); // Nov 1: a 25 hour Sunday
        s.expectWeekdayColumns("autumn");
        s.show({2026, 3, 2}, 10); // Mar 8: a 23 hour Sunday
        s.expectWeekdayColumns("spring");
    }
}

TEST(DailyStockAxis, VolumeBarsShareTheCandlesColumns) {
    for (const double dpr : {1., 2.}) {
        Scene s(dpr);
        s.select(kStock, kDay, daily({2026, 11, 2}, {2026, 12, 30}));
        s.show({2026, 12, 7}, 20);
        auto state = std::make_shared<chart::VolumeState>();
        state->style = {Qt::green, Qt::red, 0.85, 71, 22, 1, true}; // joined bars show their interval's edges
        chart::VolumeFeed feed(*state);
        feed.publish(&s.buffer, kStock, kDay, s.mapping());
        chart::VolumeBarLayer layer(state);
        const std::unique_ptr<QSGNode> node(layer.createContainer());
        const auto submitted = s.chart.currentFrameContext();
        ASSERT_TRUE(layer.render(paneFrame(submitted, submitted.surfaceBounds)));
        const auto shown = s.inView();
        const auto drawn = s.quads(node.get());
        const auto wicks = s.wicks();
        ASSERT_EQ(drawn.size(), shown.size());
        ASSERT_EQ(wicks.size(), shown.size());
        for (size_t i = 0; i < shown.size(); ++i) {
            EXPECT_NEAR(drawn[i].first, s.xOf(double(shown[i].timeStartMs)) * dpr, 0.01);
            EXPECT_NEAR(drawn[i].second - drawn[i].first, s.column() * dpr, 0.01) << "one weekday wide";
            EXPECT_GT(wicks[i].first, drawn[i].first);
            EXPECT_LT(wicks[i].second, drawn[i].second);
        }
        EXPECT_NEAR(s.xOf(double(newYork({2026, 12, 19}))), s.xOf(double(newYork({2026, 12, 21}))), 1e-6);
    }
}

TEST(DailyStockAxis, ThePointerReadsNewYorkDatesInAnyChartZone) {
    for (const char* zone : {"UTC", "Asia/Tokyo", "America/Los_Angeles"}) for (const double dpr : {1., 2.}) {
        SCOPED_TRACE(testing::Message() << zone << " dpr " << dpr);
        ASSERT_TRUE(DisplayTime::instance().setZone(zone));
        Scene s(dpr);
        s.select(kStock, kDay, daily({2026, 11, 2}, {2026, 12, 30}));
        s.show({2026, 12, 7}, 20);
        const auto shown = s.inView();
        const auto wicks = s.wicks();
        ASSERT_EQ(wicks.size(), shown.size());
        for (size_t i = 0; i < shown.size(); ++i) for (const double part : {0.03, 0.5, 0.97}) {
            s.hover(s.xOf(double(shown[i].timeStartMs) + part * kDay));
            const auto guide = s.draw();
            ASSERT_TRUE(guide.shown);
            EXPECT_TRUE(guide.onBar);
            EXPECT_EQ(qint64(guide.timeMs), shown[i].timeStartMs) << "the candle's real start";
            EXPECT_EQ(guide.xDev, int(std::lround(wicks[i].first))) << "on the drawn wick";
            EXPECT_EQ(Scene::badge(guide), dateOf(double(shown[i].timeStartMs)).toString(Qt::ISODate).toStdString());
            EXPECT_TRUE(s.chart.view()->readout().hasBar());
        }
        s.hover(s.xOf(double(newYork({2026, 12, 25}, 12))));
        auto guide = s.draw();
        EXPECT_FALSE(guide.onBar);
        EXPECT_EQ(Scene::badge(guide), "2026-12-25") << "the empty holiday has its own date";
        EXPECT_FALSE(s.chart.view()->readout().hasBar());
        s.hover(s.xOf(double(newYork({2026, 12, 31}, 23))));
        EXPECT_EQ(Scene::badge(s.draw()), "2026-12-31") << "after the newest candle";
    }
}

TEST(DailyStockAxis, LabelsNameNewYorkWeekdaysAndNeverStackOnASeam) {
    for (const char* zone : {"UTC", "Asia/Tokyo", "America/New_York"}) {
        SCOPED_TRACE(zone);
        ASSERT_TRUE(DisplayTime::instance().setZone(zone));
        Scene s(1, {1200, 320});
        s.select(kStock, kDay, daily({2025, 1, 2}, {2026, 12, 30}));
        std::vector<AxisModel::TickSnapshot> ticks;
        for (const int days : {5, 10, 24, 60, 150, 400}) {
            SCOPED_TRACE(days);
            s.show(plusWeekdays({2025, 1, 2}, 480 - days), days);
            s.labels.copyTicks(ticks);
            ASSERT_GE(ticks.size(), 2u);
            bool year = false;
            for (size_t i = 0; i < ticks.size(); ++i) {
                const auto date = dateOf(ticks[i].value);
                EXPECT_FALSE(weekend(date)) << ticks[i].label.toStdString();
                EXPECT_NEAR(ticks[i].position, s.xOf(ticks[i].value), 1e-3);
                if (i) EXPECT_GE(ticks[i].position - ticks[i - 1].position, 60);
                if (days <= 60) EXPECT_TRUE(ticks[i].label.startsWith(date.toString("d MMM"))) << ticks[i].label.toStdString();
                year |= ticks[i].label.contains("202");
            }
            EXPECT_TRUE(year);
        }
        // August 1, 2026 is a Saturday: the month is labelled at Monday the 3rd.
        s.show({2026, 5, 1}, 170);
        s.labels.copyTicks(ticks);
        const auto august = std::find_if(ticks.begin(), ticks.end(), [](const auto& t) { return t.label == "Aug"; });
        ASSERT_NE(august, ticks.end());
        EXPECT_EQ(dateOf(august->value), QDate(2026, 8, 3));
    }
}

TEST(DailyStockAxis, TheAgentApiSpeaksRealTimeAndNamesTheAxis) {
    Scene s;
    s.select(kStock, kDay, daily({2026, 11, 2}, {2026, 12, 30}));
    s.show({2026, 12, 7}, 20);
    auto data = s.viewport();
    EXPECT_EQ(data["axis"].toString(), "weekdays");
    EXPECT_EQ(data["startMs"].toInteger(), newYork({2026, 12, 7}));
    EXPECT_EQ(data["endMs"].toInteger(), newYork({2027, 1, 4}) - 2 * kDay) << "Friday's end";
    EXPECT_DOUBLE_EQ(data["zoom"].toObject()["msPerPx"].toDouble() * 640, 20. * kDay) << "ms of the drawn axis";
    EXPECT_NEAR(data["drawn"].toObject()["startMs"].toDouble(), double(newYork({2026, 12, 7})), 0.01);
    EXPECT_NEAR(data["drawn"].toObject()["endMs"].toDouble(), double(newYork({2027, 1, 2})), 0.01);
    const auto post = [&](qint64 start, qint64 end) {
        chart::ViewportRequest request;
        request.startMs = start;
        request.endMs = end;
        EXPECT_TRUE(s.chart.agentPort().applyViewportRequest(request).isEmpty());
        s.draw();
        return s.viewport();
    };
    const QString version = data["viewportVersion"].toString();
    const auto same = post(data["startMs"].toInteger(), data["endMs"].toInteger());
    EXPECT_EQ(same["viewportVersion"].toString(), version) << "what was read back changes nothing";
    data = post(newYork({2026, 12, 19}, 3), newYork({2026, 12, 20}, 9)); // a weekend alone
    EXPECT_EQ(data["startMs"].toInteger(), newYork({2026, 12, 18}));
    EXPECT_EQ(data["endMs"].toInteger(), newYork({2026, 12, 22}));
    EXPECT_FALSE(data["drawn"].isNull());
    EXPECT_EQ(s.wicks().size(), 2u) << "Friday and Monday";
}

TEST(DailyStockAxis, ARealWeekendCandleIsShownOnElapsedTime) {
    Scene s;
    const auto weekdays = daily({2026, 11, 2}, {2026, 12, 30});
    s.select(kStock, kDay, weekdays);
    s.buffer.replaceObserved(kStock, kDay, weekdays); // the first page places the view at the newest candle
    s.show({2026, 12, 7}, 20);
    ASSERT_EQ(s.viewport()["axis"].toString(), "weekdays");
    const auto window = s.dates();
    auto odd = weekdays;
    const auto saturday = newYork({2026, 12, 19});
    odd.insert(std::lower_bound(odd.begin(), odd.end(), saturday, [](const CandleBar& b, int64_t t) { return b.timeStartMs < t; }),
               CandleBar{saturday, saturday + kDay, 100, 105, 95, 101, 7, true});
    s.bars = odd;
    s.buffer.replaceObserved(kStock, kDay, odd); // a later page
    s.draw();
    EXPECT_EQ(s.viewport()["axis"].toString(), "elapsed");
    EXPECT_EQ(s.dates(), window) << "the same dates";
    EXPECT_EQ(s.wicks().size(), s.inView().size()) << "no candle is hidden";
    s.hover(s.xOf(double(saturday) + kDay / 2));
    EXPECT_EQ(qint64(s.draw().timeMs), saturday);
    s.bars = weekdays;
    s.buffer.replaceObserved(kStock, kDay, weekdays);
    s.draw();
    EXPECT_EQ(s.viewport()["axis"].toString(), "weekdays");
    EXPECT_EQ(s.dates(), window);
    s.expectWeekdayColumns("corrected");
}

// 164 days on 1228 px are 7.49 px each and draw 7 px wide, so the picture reaches almost six days past
// the stored window on both sides (more than eleven at twice the days and pixels). Every candle in that
// picture is drawn, not only those near the stored window. A weekend candle months before the view
// keeps the chart on elapsed time.
TEST(DailyStockAxis, ElapsedTimeDrawsEveryCandleBetweenTheDrawnEdges) {
    auto bars = daily({2026, 1, 2}, {2027, 7, 30});
    bars.insert(bars.begin() + 1, CandleBar{newYork({2026, 1, 3}), newYork({2026, 1, 4}), 100, 105, 95, 101, 7, true});
    for (const int dpr : {1, 2}) {
        SCOPED_TRACE(testing::Message() << "dpr " << dpr);
        Scene s(dpr, {1228, 320});
        s.select(kStock, kDay, bars);
        const QDate from(2026, 7, 21);
        for (const int days : {175, 164}) { // 7.02 px, then 7.49: both 7 px wide whatever was drawn before
            s.chart.view()->setViewport(newYork(from), newYork(from.addDays(days * dpr)), 50, 150);
            s.draw();
        }
        ASSERT_EQ(s.viewport()["axis"].toString(), "elapsed");
        ASSERT_DOUBLE_EQ(s.column() * dpr, 7);
        // Each candle in the picture has one wick, inside its own day.
        const auto expectAll = [&](const char* stage) {
            SCOPED_TRACE(stage);
            const auto shown = s.inView();
            const auto drawn = s.wicks();
            ASSERT_FALSE(drawn.empty());
            EXPECT_GT(drawn.front().first, s.xOf(double(shown.front().timeStartMs)) * dpr) << "the left edge";
            EXPECT_LT(drawn.front().second, s.xOf(double(shown.front().timeEndMs)) * dpr) << "the left edge";
            ASSERT_EQ(drawn.size(), shown.size());
            for (size_t i = 0; i < shown.size(); ++i) {
                SCOPED_TRACE(dateOf(double(shown[i].timeStartMs)).toString(Qt::ISODate).toStdString());
                EXPECT_GT(drawn[i].first, s.xOf(double(shown[i].timeStartMs)) * dpr);
                EXPECT_LT(drawn[i].second, s.xOf(double(shown[i].timeEndMs)) * dpr);
            }
        };
        const auto shown = s.inView();
        const auto stored = s.dates();
        ASSERT_GE(std::count_if(shown.begin(), shown.end(),
                                [&](const CandleBar& b) { return b.timeStartMs < stored.first - 2 * kDay; }), 3);
        ASSERT_GE(std::count_if(shown.begin(), shown.end(),
                                [&](const CandleBar& b) { return b.timeStartMs > stored.second + 2 * kDay; }), 2);
        expectAll("at rest");
        // A drag moves the picture before the stored window follows on release.
        auto* view = s.chart.view();
        view->beginPanAt(600, 160);
        for (const int x : {650, 560}) {
            view->updatePanAt(x, 160);
            s.draw();
            expectAll(x > 600 ? "dragged to older days" : "dragged to newer days");
        }
        view->endPanAt();
        s.draw();
        expectAll("released");
    }
}

// 75 columns on 640 px are 8.53 px each. They stay 8 px wide when zoomed in from 80 of exactly 8 px,
// and would be 9 px wide without that history. A page with a weekend candle, then a corrected one,
// takes the chart to elapsed time and back. The odd candle is months before the view.
TEST(DailyStockAxis, ChangingTheAxisAndBackDrawsTheSameCandles) {
    const auto weekdays = daily({2026, 1, 2}, {2026, 12, 30});
    auto odd = weekdays;
    odd.insert(odd.begin() + 1, CandleBar{newYork({2026, 1, 3}), newYork({2026, 1, 4}), 100, 105, 95, 101, 7, true});
    const QDate from(2026, 6, 1);
    for (const bool startsOnWeekdays : {true, false}) {
        SCOPED_TRACE(startsOnWeekdays ? "weekdays first" : "elapsed first");
        Scene s;
        const auto page = [&](bool skips) {
            s.bars = skips ? weekdays : odd;
            s.buffer.replaceObserved(kStock, kDay, s.bars);
            s.draw();
            EXPECT_EQ(s.viewport()["axis"].toString(), skips ? "weekdays" : "elapsed");
        };
        s.select(kStock, kDay, startsOnWeekdays ? weekdays : odd);
        page(startsOnWeekdays);
        const auto view = [&](int days) {
            const auto to = startsOnWeekdays ? plusWeekdays(from, days) : from.addDays(days);
            s.chart.view()->setViewport(newYork(from), newYork(to), 50, 150);
            s.draw();
            ASSERT_DOUBLE_EQ(s.column(), 8) << days;
        };
        ASSERT_NO_FATAL_FAILURE(view(80));
        ASSERT_NO_FATAL_FAILURE(view(75));
        const auto window = s.dates();
        const auto before = s.wicks();
        const auto edges = std::pair{s.mapping().viewStartMs, s.mapping().viewEndMs};
        for (int trip = 0; trip < 2; ++trip) {
            page(!startsOnWeekdays);
            EXPECT_NE(s.column(), 8);
            page(startsOnWeekdays);
            EXPECT_DOUBLE_EQ(s.column(), 8);
            EXPECT_EQ(s.dates(), window);
            EXPECT_EQ((std::pair{s.mapping().viewStartMs, s.mapping().viewEndMs}), edges);
            EXPECT_EQ(s.wicks(), before) << "the same candles in the same pixels";
        }
    }
}

TEST(DailyStockAxis, OtherChartsStayOnElapsedTime) {
    Scene s;
    s.select(kStock, kDay, daily({2026, 11, 2}, {2026, 12, 30}));
    s.show({2026, 12, 7}, 20);
    ASSERT_TRUE(s.skipsWeekends());
    s.chart.view()->zoomClicks(1, 320, 160, true, false); // left in flight
    const auto linear = [&](const char* stage) {
        SCOPED_TRACE(stage);
        s.draw();
        EXPECT_FALSE(s.skipsWeekends());
        EXPECT_FALSE(s.viewport().contains("axis"));
        const double thursday = double(newYork({2026, 12, 17}));
        EXPECT_NEAR(s.xOf(thursday + 4 * kDay) - s.xOf(thursday), 4 * (s.xOf(thursday + kDay) - s.xOf(thursday)), 1e-3);
        EXPECT_GT(s.dates().first, newYork({2024, 1, 1})) << "no weekday ms as a date";
        EXPECT_LT(s.dates().second, newYork({2032, 1, 1}));
        EXPECT_EQ(qint64(s.mapping().viewStartMs), qint64(TradeBubbleRendererTest::frame(s.chart).context.raster.drawnStartMs));
    };
    s.select("BTC-USD", kDay, {});
    linear("crypto at the same interval");
    for (const int64_t tf : {int64_t(900'000), 4 * kHour, 7 * kDay, 30 * kDay}) {
        s.select(kStock, tf, {});
        linear("another stock interval");
    }
    s.select(kStock, kDay, daily({2026, 11, 2}, {2026, 12, 30}));
    s.show({2026, 12, 7}, 20);
    s.expectWeekdayColumns("back again");
}

TEST(DailyStockAxis, DragsPansAndZoomsKeepTheDateUnderThePointer) {
    Scene s;
    s.select(kStock, kDay, daily({2026, 1, 2}, {2026, 12, 30}));
    s.show({2026, 11, 30}, 20);
    auto* view = s.chart.view();
    const double held = 400;
    const double date = s.mapping().screenXToTime(held);
    view->beginPanAt(held, 160);
    for (const int x : {410, 433, 560, 390, 520}) {
        view->updatePanAt(x, 160);
        s.draw();
        EXPECT_NEAR(s.xOf(date), x, 1e-3) << "1:1 with the hand, over weekends too";
        s.expectWeekdayColumns("dragging");
    }
    view->endPanAt();
    s.draw();
    EXPECT_NEAR(s.xOf(date), 520, 1e-3);
    s.expectWeekdayColumns("released");
    for (const int clicks : {-1, -1, 1, 1, 1}) {
        const double anchor = s.mapping().screenXToTime(520);
        view->zoomClicks(clicks, 520, 160, true, false);
        for (int i = 0; i < 3; ++i) {
            s.clock += 25;
            s.chart.polish();
            s.draw();
            EXPECT_NEAR(s.xOf(anchor), 520, 0.51);
            s.expectWeekdayColumns("gliding");
        }
        s.clock += 1000;
        s.chart.polish();
        s.draw();
        EXPECT_NEAR(s.xOf(anchor), 520, 0.51) << "the zoom anchor";
        s.expectWeekdayColumns("landed");
    }
    // The newest hundred candles, whatever weekends and holidays lie between them.
    ASSERT_TRUE(view->controller().commands().fitRecentCandles());
    s.draw();
    EXPECT_NEAR(double(s.wicks().size()), 100, 5) << "columns round to whole pixels";
    s.expectWeekdayColumns("the recent fit");
    s.show({2026, 12, 4}, 16); // 40 px columns
    view->controller().keyboardPan().setOwnsKeys([] { return true; });
    ASSERT_TRUE(view->pressViewKey(Qt::Key_D, Qt::ShiftModifier, false));
    view->stopKeyboardPan();
    s.draw();
    EXPECT_EQ(s.dates().first, newYork({2026, 12, 7})) << "one tap from Friday is Monday";
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
