#include "AgentApiCodec.hpp"
#include "AgentApiSnapshots.hpp"
#include "AgentApiOperations.hpp"
#include "CandleSeriesBuffer.hpp"
#include "marketdata/model/TradeData.h"
#include "config/ConfigTypes.hpp"
#include "../render/heatmap/HeatmapSettingsStore.hpp"
#include <gtest/gtest.h>
#include <QJsonDocument>
#include <QJsonArray>
#include <QMap>
#include <cmath>
#include <functional>
#include <limits>

using namespace AgentApi;

// Execution-axis positions are never passed off as times: the reply names the axis and
// carries each candle's exchange time.
TEST(AgentApiSnapshots, TickCandlesNameTheirAxis) {
    CandleSeriesBuffer buffer;
    CandleSeriesBuffer::CandleBar bar;
    bar.timeStartMs = 10'000'000'000; bar.timeEndMs = bar.timeStartMs + 100'000;
    bar.open = bar.high = bar.low = bar.close = 45'000; bar.volume = 1;
    bar.exchangeMs = 1'797'552'000'123;
    buffer.replaceObserved("TICK:BTC-USD", 100'000, {bar});
    Metadata meta;
    meta.symbol = "TICK:BTC-USD";
    const auto ticks = captureCandles(buffer, meta.symbol, 0, 20'000'000'000, 100'000, 10, meta);
    ASSERT_TRUE(ticks);
    const auto data = candlesJson(*ticks)["data"].toObject();
    EXPECT_EQ(data["axis"].toString(), "executions");
    EXPECT_EQ(data["unitsPerExecution"].toInt(), 1000);
    EXPECT_EQ(data["bars"].toArray().first()["exchangeMs"].toInteger(), 1'797'552'000'123);
    ViewportSnapshot view;
    view.meta = meta;
    EXPECT_EQ(viewportJson(view)["data"].toObject()["axis"].toString(), "executions");
    view.meta.symbol = "BTC-USD";
    EXPECT_FALSE(viewportJson(view)["data"].toObject().contains("axis"));
    // A 1D stock chart: the bounds stay real, the scale is the axis' own.
    view.meta.symbol = "EQ:AAPL";
    view.startMs = 1'797'570'000'000; // Fri Dec 18 to Tue Dec 22, 2026
    view.endMs = 1'797'915'600'000;
    view.widthPx = 1000;
    view.axisSpanMs = 172'800'000;
    view.skipsWeekends = true;
    auto stock = viewportJson(view)["data"].toObject();
    EXPECT_EQ(stock["axis"].toString(), "weekdays");
    EXPECT_EQ(stock["endMs"].toInteger() - stock["startMs"].toInteger(), 4 * 86'400'000LL);
    EXPECT_DOUBLE_EQ(stock["zoom"].toObject()["msPerPx"].toDouble(), 172'800);
    view.skipsWeekends = false;
    EXPECT_EQ(viewportJson(view)["data"].toObject()["axis"].toString(), "elapsed");
}

TEST(AgentApiControls, BodiesAndBounds) {
    auto check = [](const char* path, const char* body) {
        return validateControl({"POST", path, {}, body}, QList<qint64>{60000, 300000});
    };
    EXPECT_EQ(check("/api/v1/symbol", R"({"symbol":"ETH-USD"})").body.symbol, "ETH-USD");
    EXPECT_EQ(check("/api/v1/symbol", R"({"symbol":"EQ:AAPL"})").body.symbol, "EQ:AAPL");
    auto month = validateControl({"POST", "/api/v1/timeframe", {}, R"({"candleTimeframeMs":2592000000})"},
                                 QList<qint64>{2592000000LL});
    EXPECT_EQ(month.status, 200);
    EXPECT_EQ(month.body.timeframeMs, 2592000000LL);
    EXPECT_EQ(check("/api/v1/symbol", R"({"symbol":"../BAD"})").status, 422);
    EXPECT_EQ(check("/api/v1/symbol", R"({"symbol":"TICK:BTC-USD"})").status, 422) << "a replay is chosen at launch";
    EXPECT_EQ(check("/api/v1/timeframe", R"({"candleTimeframeMs":60000})").body.timeframeMs, 60000);
    EXPECT_EQ(check("/api/v1/timeframe", R"({"heatmapTimeframeMs":60000,"candleTimeframeMs":300000})").status, 422);
    EXPECT_EQ(check("/api/v1/timeframe", R"({"heatmapTimeframeMs":1000})").code, "timeframe_unavailable");
    EXPECT_EQ(check("/api/v1/viewport", R"({"startMs":1,"endMs":10,"priceMin":1,"priceMax":2})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"startMs":1})").status, 422);
    EXPECT_EQ(check("/api/v1/viewport", R"({"startMs":1,"endMs":10,"followLive":true})").status, 422);
    EXPECT_EQ(check("/api/v1/viewport", R"({"priceMin":1,"priceMax":2,"followLive":true})").status, 422);
    EXPECT_EQ(check("/api/v1/viewport", R"({"priceMin":2,"priceMax":1})").status, 422);
    // Auto-fit (the axis double-click action): one of time/price/both, alone.
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"price"})").body.fit, "price");
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"time"})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"both"})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"all"})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":true})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"price","followLive":true})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"time","startMs":1,"endMs":10})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/viewport", R"({"fit":"default"})").body.fit, "default");
    // The auto price scale toggle: a boolean; on cannot come with price bounds or fit.
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":true})").body.autoScale, std::optional<bool>(true));
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":false,"priceMin":1,"priceMax":2})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":true,"startMs":1,"endMs":10})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":1})").code, "invalid_auto_scale");
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":true,"priceMin":1,"priceMax":2})").code, "invalid_auto_scale");
    EXPECT_EQ(check("/api/v1/viewport", R"({"autoScale":true,"fit":"price"})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":true})").body.lockMid, std::optional<bool>(true));
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":false,"autoScale":true})").status, 200);
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":"yes"})").code, "invalid_lock_mid");
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":true,"autoScale":true})").code, "invalid_lock_mid");
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":true,"priceMin":1,"priceMax":2})").code, "invalid_lock_mid");
    EXPECT_EQ(check("/api/v1/viewport", R"({"lockMid":true,"fit":"time"})").code, "invalid_fit");
    EXPECT_EQ(check("/api/v1/layers", R"({"heatmap":true,"candles":false,"profiles":true})").body.layers.size(), 3);
    EXPECT_EQ(check("/api/v1/layers", R"({"profiles":1})").status, 422);
    EXPECT_EQ(check("/api/v1/layers", R"({"unknown":true})").status, 422);
    // The retired TPO and volume-profile layers and the old TPO layout are unknown keys.
    for (const char* retired : {R"({"tpo":true})", R"({"volumeProfile":true})", R"({"tpoLayout":"split"})"})
        EXPECT_EQ(check("/api/v1/layers", retired).status, 422) << retired;
    EXPECT_EQ(check("/api/v1/layers", R"({"profiles":true,"tpoTheme":"calm"})").body.layers.size(), 2);
    EXPECT_EQ(check("/api/v1/layers", R"({"tpoTheme":true})").status, 422);
    EXPECT_EQ(check("/api/v1/layers", R"({"tpoTheme":"indigo","tpoPreset":"blocks"})").body.layers.size(), 2);
    EXPECT_EQ(check("/api/v1/layers", R"({"tpoPreset":"custom"})").status, 422);
    EXPECT_EQ(check("/api/v1/layers", R"({"ladder":true})").body.layers.size(), 1);
    EXPECT_EQ(check("/api/v1/layers", R"({"ladder":"on"})").status, 422);
    EXPECT_EQ(check("/api/v1/layers", R"({"wallRadar":true})").body.layers.size(), 1);
    EXPECT_EQ(check("/api/v1/layers", R"({"wallRadar":"on"})").status, 422);
}

TEST(AgentApiControls, PostParserAndWaitValidation) {
    RequestParser parser;
    const QByteArray body = R"({"symbol":"ETH-USD"})";
    const QByteArray head = "POST /api/v1/symbol HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: "
        + QByteArray::number(body.size()) + "\r\n\r\n";
    EXPECT_EQ(parser.feed(head + body.left(5)).kind, ParseResult::Kind::Incomplete);
    const auto parsed = parser.feed(body.mid(5));
    EXPECT_EQ(parsed.kind, ParseResult::Kind::Complete);
    EXPECT_EQ(parsed.request.body, body);
    RequestParser badMethod;
    EXPECT_EQ(badMethod.feed("GET /api/v1/symbol HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/operations/o1", "waitMs=5000"}).status, 200);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/operations/o1", "waitMs=5001"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "afterOperation=o1&waitMs=5000"}).status, 200);
}

TEST(AgentApiControls, DocksValidateIdsFocusAndHideAll) {
    const QJsonObject current{{"heatmap", true}, {"orderBook", true}, {"watchlist", false}};
    auto check = [&](const char* body) {
        return validateControl({"POST", "/api/v1/docks", {}, body}, std::nullopt, current);
    };
    EXPECT_EQ(check(R"({"focus":"heatmap"})").body.dockFocus, "heatmap");
    EXPECT_EQ(check(R"({"visible":{"orderBook":false}})").status, 200);
    EXPECT_EQ(check(R"({"visible":{"heatmap":false,"orderBook":false}})").code, "hide_all_docks");
    const auto unknown = check(R"({"visible":{"missing":false}})");
    EXPECT_EQ(unknown.status, 422);
    EXPECT_EQ(unknown.code, "unknown_dock");
    EXPECT_TRUE(unknown.message.contains("heatmap"));
    EXPECT_EQ(check(R"({"focus":"missing"})").code, "unknown_dock");
    EXPECT_EQ(check(R"({"focus":"heatmap","visible":{"orderBook":false}})").status, 422);
    EXPECT_EQ(check(R"({"visible":{"orderBook":0}})").status, 422);
    EXPECT_EQ(check(R"({"focus":"heatmap","persist":true})").body.persistDocks, true);
    EXPECT_EQ(check(R"({"focus":"heatmap"})").body.persistDocks, false);
    RequestParser get;
    EXPECT_EQ(get.feed("GET /api/v1/docks HTTP/1.1\r\nHost: localhost\r\n\r\n").kind, ParseResult::Kind::Complete);
}

TEST(AgentApiControls, OperationStateWithFakeFrameAck) {
    Operations ops;
    const auto first = ops.apply("viewport", 42);
    EXPECT_EQ(ops.find(first.id)->status, "applied");
    ops.poll(0, 0); // hidden window / no frame: waiting expires with applied status
    EXPECT_EQ(ops.find(first.id)->status, "applied");
    EXPECT_TRUE(shouldDefer(*ops.find(first.id), 99, 100));
    EXPECT_FALSE(shouldDefer(*ops.find(first.id), 100, 100));
    const auto second = ops.apply("viewport", 43);
    EXPECT_EQ(ops.find(first.id)->status, "superseded");
    ops.poll(second.revision, 912);
    EXPECT_EQ(ops.find(second.id)->status, "rendered");
    EXPECT_EQ(ops.find(second.id)->frameId, 912);
    const auto failed = ops.apply("symbol", 43);
    ops.fail(failed.id);
    ops.poll(failed.revision, 913);
    EXPECT_EQ(ops.find(failed.id)->status, "failed");
    EXPECT_FALSE(ops.find("o99999").has_value());
}

TEST(AgentApiControls, PendingSymbolRequiresANewFrameAfterActivation) {
    Operations ops;
    const auto symbol = ops.apply("symbol", 10, true);
    const auto other = ops.apply("timeframe", 11);
    ops.poll(other.revision, 42);
    EXPECT_EQ(ops.find(symbol.id)->status, "pending");
    const auto activated = ops.activate(symbol.id);
    ASSERT_TRUE(activated.has_value());
    EXPECT_GT(activated->revision, other.revision);
    ops.poll(other.revision, 43);
    EXPECT_EQ(ops.find(symbol.id)->status, "applied");
    ops.poll(activated->revision, 44);
    EXPECT_EQ(ops.find(symbol.id)->status, "rendered");
    EXPECT_EQ(ops.find(symbol.id)->frameId, 44u);
}

namespace {
QByteArray request(const QByteArray& path, const QByteArray& extra = {}) {
    return "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:17100\r\n" + extra + "\r\n";
}
}

TEST(AgentApiCodec, FragmentedHeaderAndBody) {
    RequestParser p;
    const QByteArray r = request("/api/v1/state", "Content-Length: 0\r\n");
    EXPECT_EQ(p.feed(r.left(10)).kind, ParseResult::Kind::Incomplete);
    EXPECT_EQ(p.feed(r.mid(10, 21)).kind, ParseResult::Kind::Incomplete);
    auto parsed = p.feed(r.mid(31));
    EXPECT_EQ(parsed.kind, ParseResult::Kind::Complete);
    EXPECT_EQ(parsed.request.path, "/api/v1/state");
    RequestParser body;
    const QByteArray withBody = "POST /api/v1/state HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nABCD";
    EXPECT_EQ(body.feed(withBody.left(withBody.size()-2)).kind, ParseResult::Kind::Incomplete);
    parsed = body.feed("CD");
    EXPECT_EQ(parsed.status, 405);
}
TEST(AgentApiCodec, LimitsAndMalformedInput) {
    RequestParser headers;
    EXPECT_EQ(headers.feed(QByteArray(8193, 'a')).status, 431);
    RequestParser body;
    EXPECT_EQ(body.feed(request("/api/v1/state", "Content-Length: 16385\r\n")).status, 413);
    RequestParser extra;
    EXPECT_EQ(extra.feed(request("/api/v1/state") + "x").status, 400);
    RequestParser transfer;
    EXPECT_EQ(transfer.feed(request("/api/v1/state", "Transfer-Encoding: chunked\r\n")).status, 400);
}
TEST(AgentApiCodec, RouteAndOriginHostValidation) {
    RequestParser method;
    EXPECT_EQ(method.feed("POST /api/v1/state HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
    RequestParser route;
    EXPECT_EQ(route.feed(request("/api/v1/missing")).status, 404);
    RequestParser origin;
    EXPECT_EQ(origin.feed(request("/api/v1/state", "Origin: http://localhost\r\n")).status, 403);
    RequestParser host;
    EXPECT_EQ(host.feed("GET /api/v1/state HTTP/1.1\r\nHost: evil.example\r\n\r\n").status, 403);
    RequestParser noHost;
    EXPECT_EQ(noHost.feed("GET /api/v1/state HTTP/1.1\r\n\r\n").status, 403);
    RequestParser legacy;
    EXPECT_EQ(legacy.feed(request("/screenshot?name=a")).kind, ParseResult::Kind::Complete);
}

TEST(AgentApiWalls, QueryLimitsAndJson) {
    RequestParser parser;
    EXPECT_EQ(parser.feed(request("/api/v1/heatmap/walls?limit=2")).kind, ParseResult::Kind::Complete);
    auto valid = validateQuery({"GET", "/api/v1/heatmap/walls",
        "startMs=100&endMs=200&priceMin=99.5&priceMax=100.5&minQty=0.25&limit=100&symbol=BTC-USD"}, "BTC-USD");
    EXPECT_EQ(valid.status, 200);
    EXPECT_EQ(valid.walls.limit, 100);
    EXPECT_DOUBLE_EQ(valid.walls.minQty, 0.25);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "limit=101"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "limit=0"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "limit=1&limit=2"}).status, 400);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "minQty=-1"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "priceMin=2&priceMax=1"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "startMs=2&endMs=1"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/walls", "symbol=ETH-USD"}, "BTC-USD").status, 409);
    WallsSnapshot snapshot;
    snapshot.meta = {"s1", "BTC-USD", 1, 100, false, "partial", false};
    snapshot.data.loadedStartMs = 0;
    snapshot.data.loadedEndMs = 200;
    snapshot.data.bandTick = 0.5;
    snapshot.data.recordedColumns = 1;
    snapshot.data.missingColumns = 1;
    snapshot.data.walls.push_back({100, 99.5, 100, true, 2, 199.5, false});
    const auto json = wallsJson(snapshot);
    EXPECT_EQ(json.value("data").toObject().value("basis").toString(), "recording-twap-sum");
    EXPECT_EQ(json.value("data").toObject().value("walls").toArray().first().toObject().value("side").toString(), "ask");
    EXPECT_EQ(json.value("meta").toObject().value("coverage").toString(), "partial");
}
TEST(AgentApiWalls, GpuPeriodTickAndPersistenceMetadata) {
    auto parse = [](QString query) { return validateQuery({"GET", "/api/v1/heatmap/walls", query}, "BTC-USD"); };
    const auto q = parse("from_ms=100&to_ms=200&tick=5");
    EXPECT_EQ(q.status, 200); EXPECT_EQ(q.walls.startMs, 100); EXPECT_EQ(q.walls.endMs, 200); EXPECT_EQ(q.walls.tick, 5);
    for (const auto* bad : {"from_ms=100", "to_ms=200", "from_ms=200&to_ms=100", "from_ms=-1&to_ms=200",
                           "from_ms=1.5&to_ms=200", "tick=0", "tick=-1", "tick=nan", "tick=inf"})
        EXPECT_EQ(parse(bad).status, 422) << bad;
    EXPECT_EQ(parse("from_ms=100&startMs=100&to_ms=200").status, 400);
    WallsSnapshot snapshot;
    snapshot.data.bandTick = 5;
    snapshot.data.rangeStartMs = 100; snapshot.data.rangeEndMs = 200;
    snapshot.data.rangePriceMin = 90; snapshot.data.rangePriceMax = 110;
    snapshot.data.unknownRows = true;
    snapshot.data.walls.push_back({100, 95, 100, false, 2, 195, true, 1.5, 100, 150, 2, 1.75, .5});
    const auto data = wallsJson(snapshot)["data"].toObject();
    EXPECT_EQ(data["tick"], 5);
    EXPECT_EQ(data["range"].toObject()["from_ms"].toDouble(), 100);
    EXPECT_TRUE(data["unknownRows"].toBool());
    const auto wall = data["walls"].toArray().first().toObject();
    EXPECT_EQ(wall["rank"], 1); EXPECT_EQ(wall["columns"], 2); EXPECT_EQ(wall["meanQty"], 1.5);
    EXPECT_EQ(wall["qualifyingMeanQty"], 1.75); EXPECT_EQ(wall["qualifyingFraction"], .5);
    EXPECT_TRUE(wall["forming"].toBool());
}
TEST(AgentApiWalls, TheLiveBookIsItsOwnSectionAndUnknownIsNotEmpty) {
    WallsSnapshot s;
    const auto resting = [&]() -> QJsonValue { return wallsJson(s)["data"].toObject()["resting"]; };
    EXPECT_TRUE(resting().isNull());
    EXPECT_STREQ(wallsCoverage(s.data), "unknown");
    auto& r = s.data.resting.emplace();
    EXPECT_EQ(resting()["status"], "unknown"); EXPECT_EQ(resting()["reason"], "no_book");
    EXPECT_TRUE(resting()["levels"].isNull()); EXPECT_TRUE(resting()["knownRange"].isNull());
    EXPECT_STREQ(wallsCoverage(s.data), "unknown");
    s.data.recordedColumns = 3;
    EXPECT_STREQ(wallsCoverage(s.data), "partial") << "an unknown book is not complete";
    for (const auto& [state, reason] : {std::pair{heatmap::RestingState::AwaitingCandle, "awaiting_candle"},
             {heatmap::RestingState::NoLiveColumn, "no_live_column"}, {heatmap::RestingState::UnknownPrices, "unknown_prices"}}) {
        r.state = state;
        EXPECT_EQ(resting()["reason"], reason); EXPECT_TRUE(resting()["levels"].isNull());
    }
    r.state = heatmap::RestingState::Known; r.unknownRows = false;
    r.bucketStartMs = 60000; r.knownLow = 90; r.knownHigh = 110;
    EXPECT_EQ(resting()["status"], "known"); EXPECT_TRUE(resting()["reason"].isNull());
    EXPECT_TRUE(resting()["levels"].isArray()); EXPECT_TRUE(resting()["levels"].toArray().isEmpty());
    EXPECT_TRUE(resting()["extendedToMs"].isNull());
    EXPECT_STREQ(wallsCoverage(s.data), "complete");
    s.data.recordedColumns = 0;
    EXPECT_STREQ(wallsCoverage(s.data), "complete");
    r.unknownRows = true; r.extendedToMs = 180000;
    r.levels.push_back({95, 100, true, 2, 195});
    EXPECT_STREQ(wallsCoverage(s.data), "partial");
    EXPECT_EQ(resting()["basis"], "live-book-instant"); EXPECT_EQ(resting()["extendedToMs"].toDouble(), 180000);
    EXPECT_EQ(resting()["knownRange"].toArray(), (QJsonArray{90, 110}));
    const auto level = resting()["levels"].toArray().first().toObject();
    EXPECT_EQ(level["rank"], 1); EXPECT_EQ(level["side"], "ask"); EXPECT_EQ(level["qty"], 2); EXPECT_FALSE(level.contains("meanQty"));
    const auto data = wallsJson(s)["data"].toObject();
    EXPECT_EQ(data["basis"], "recording-twap-sum"); EXPECT_TRUE(data["walls"].toArray().isEmpty());
}
TEST(AgentApiCodec, EnvelopeAndUnknowns) {
    StateSnapshot s;
    s.meta = {"session", "BTC-USD", 7, 1790596800000, true, "unknown", false};
    s.serverHost = "127.0.0.1";
    s.servedTimeframesMs = QList<qint64>{60000};
    s.candlesLayer = true;
    const auto obj = stateJson(s);
    ASSERT_TRUE(obj.value("ok").toBool());
    const auto meta = obj.value("meta").toObject();
    EXPECT_EQ(meta.value("selectionEpoch").toString(), "7");
    EXPECT_EQ(meta.value("sessionId").toString(), "session");
    EXPECT_EQ(meta.value("source").toString(), "gui-cache");
    EXPECT_TRUE(meta.value("stale").toBool());
    const auto data = obj.value("data").toObject();
    const auto config = data.value("serverConfig").toObject();
    EXPECT_TRUE(config.value("defaultSymbols").isNull());
    const auto heatmap = config.value("heatmap").toObject();
    EXPECT_TRUE(heatmap.value("configuredTimeframesMs").isNull());
    EXPECT_TRUE(heatmap.value("retentionColumns").isNull());
    EXPECT_EQ(heatmap.value("servedTimeframesMs").toArray().size(), 1);
    EXPECT_TRUE(data.value("lastReceivedAtMs").toObject().value("trades").isNull());
    const auto received = data.value("lastReceivedAtMs").toObject();
    for (const char* retired : {"footprint", "tpo", "volumeProfile"})
        EXPECT_FALSE(received.contains(retired)) << retired;
    EXPECT_TRUE(data.value("layers").toObject().value("heatmap").isNull());
    EXPECT_TRUE(data.value("layers").toObject().value("ladder").isNull());
    EXPECT_TRUE(data.value("layers").toObject().value("wallRadar").isNull());
    s.ladderLayer = true;
    EXPECT_TRUE(stateJson(s).value("data").toObject().value("layers").toObject().value("ladder").toBool());
    EXPECT_FALSE(stateJson(s).value("data").toObject().value("layers").toObject().value("wallRadar").toBool());
    s.wallRadarLayer = true;
    EXPECT_TRUE(stateJson(s).value("data").toObject().value("layers").toObject().value("wallRadar").toBool());
    EXPECT_TRUE(data.value("render").toObject().value("frameP50Ms").isNull());
    EXPECT_TRUE(data.value("lastSubscriptionRefusal").isNull());
    s.lastSubscriptionRefusal = {{"symbol", "ETH-USD"}, {"maxConnections", 8}, {"message", "cap reached"}};
    EXPECT_EQ(stateJson(s).value("data").toObject().value("lastSubscriptionRefusal").toObject(), s.lastSubscriptionRefusal);
    s.frameP50Ms = 4.5;
    s.frameP95Ms = 7.25;
    s.renderRateHz = 20.0;
    s.frameIdle = true;
    const auto render = stateJson(s).value("data").toObject().value("render").toObject();
    EXPECT_DOUBLE_EQ(render.value("frameP50Ms").toDouble(), 4.5);
    EXPECT_DOUBLE_EQ(render.value("frameP95Ms").toDouble(), 7.25);
    EXPECT_DOUBLE_EQ(render.value("rateHz").toDouble(), 20.0);
    EXPECT_TRUE(render.value("idle").toBool());
    const auto err = error("invalid_range", "startMs must precede endMs");
    EXPECT_FALSE(err.value("ok").toBool());
    EXPECT_EQ(err.value("error").toObject().value("code").toString(), "invalid_range");
    EXPECT_FALSE(err.contains("data"));
}
TEST(AgentApiCodec, ViewportFixtureAndNullZoom) {
    ViewportSnapshot s;
    s.meta = {"s", "BTC-USD", 3, 1790596800000, false, "partial", false};
    s.startMs = 1790593200000;
    s.endMs = 1790596800000;
    s.priceMin = 64000;
    s.priceMax = 65000;
    s.heatmapTimeframeMs = 60000;
    s.candleTimeframeMs = 60000;
    s.followLive = false;
    s.autoScale = false;
    s.lockMid = true;
    s.viewportVersion = 42;
    s.widthPx = 1200;
    s.heightPx = 600;
    auto data = viewportJson(s).value("data").toObject();
    EXPECT_EQ(data.value("viewportVersion").toString(), "42");
    EXPECT_FALSE(data.value("autoScale").toBool());
    EXPECT_TRUE(data.value("lockMid").toBool());
    EXPECT_DOUBLE_EQ(data.value("zoom").toObject().value("msPerPx").toDouble(), 3000);
    EXPECT_NEAR(data.value("zoom").toObject().value("pricePerPx").toDouble(), 1.6666667, 1e-6);
    s.widthPx.reset();
    data = viewportJson(s).value("data").toObject();
    EXPECT_TRUE(data.value("widthPx").isNull());
    EXPECT_TRUE(data.value("zoom").toObject().value("msPerPx").isNull());
    EXPECT_TRUE(data.value("drawn").isNull()) << "no frame drawn yet";
    // Whole-pixel mapping: what the last frame drew (the raster camera).
    s.drawn = ViewportSnapshot::Drawn{1790593187500.0, 1790596787500.0, 63999.5, 65000.5, 2, 16, 2.0};
    const auto drawn = viewportJson(s).value("data").toObject().value("drawn").toObject();
    EXPECT_DOUBLE_EQ(drawn.value("startMs").toDouble(), 1790593187500.0);
    EXPECT_DOUBLE_EQ(drawn.value("endMs").toDouble(), 1790596787500.0);
    EXPECT_DOUBLE_EQ(drawn.value("priceMin").toDouble(), 63999.5);
    EXPECT_DOUBLE_EQ(drawn.value("priceMax").toDouble(), 65000.5);
    EXPECT_EQ(drawn.value("rowPx").toInt(), 2);
    EXPECT_EQ(drawn.value("colPx").toInt(), 16);
    EXPECT_DOUBLE_EQ(drawn.value("dpr").toDouble(), 2.0);
}

TEST(AgentApiCodec, QueryValidation) {
    EXPECT_EQ(validateQuery({"GET", "/api/v1/state", "symbol=ETH-USD"}, "BTC-USD").status, 409);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/viewport", "unexpected=1"}, "BTC-USD").status, 400);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/state", "symbol=BTC-USD"}, "BTC-USD").status, 200);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/state", "symbol=BTC-USD&symbol=BTC-USD"}, "BTC-USD").status, 400);
    const auto screenshot = validateQuery({"GET", "/api/v1/screenshot", "name=review&target=heatmap"});
    EXPECT_EQ(screenshot.status, 200);
    EXPECT_EQ(screenshot.screenshotName, "review");
    EXPECT_EQ(screenshot.screenshotTarget, "heatmap");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "name=../outside"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "target=unknown"}).status, 422);
    for (const char *target : {"settings", "settings:Look", "settings:Budgets", "settings:Debug", "settings:Live",
                               "settings:Chart", "settings:Candles", "settings:Volume", "settings:Heatmap",
                               "settings:Footprint", "settings:Order Flow", "settings:Trades", "settings:TPO",
                               "settings:Tick", "settings:Advanced", "telemetry", "toolbar", "chartmenu",
                               "orderBook", "watchlist", "stockChart", "paperTrading", "sec",
                               "copenet", "statusBar", "window"})
        EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", QString("target=") + target}).status, 200) << target;
    RequestParser parser;
    const auto encoded = parser.feed(request("/api/v1/screenshot?target=settings%3AOrder%20Flow"));
    ASSERT_EQ(encoded.kind, ParseResult::Kind::Complete);
    const auto section = validateQuery(encoded.request);
    ASSERT_EQ(section.status, 200);
    EXPECT_EQ(section.screenshotTarget, "settings:Order Flow");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "target=lab"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "target=aiCommentary"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "target=screener"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "target=settings:Nope"}).status, 422);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/screenshot", "afterOperation=o1"}).status, 200);
}

TEST(AgentApiCodec, AdvertisedCapabilitiesOnly) {
    ServerConfig config;
    config.chart.servedTimeframesMs = {60000};
    config.chart.timeframesMs = {1000, 60000};
    config.tradeOverlays.retentionColumns = 4096;
    config.advertisedFields = {"chart.servedTimeframesMs", "tradeOverlays.retentionColumns"};
    StateSnapshot state;
    applyAdvertisedServerConfig(state, config);
    ASSERT_TRUE(state.servedTimeframesMs.has_value());
    EXPECT_EQ(state.servedTimeframesMs->size(), 1);
    EXPECT_EQ(state.retentionColumns, 4096);
    EXPECT_FALSE(state.configuredTimeframesMs.has_value());
    EXPECT_FALSE(state.defaultSymbols.has_value());
    const auto heatmap = stateJson(state)["data"].toObject()["serverConfig"].toObject()["heatmap"].toObject();
    EXPECT_EQ(heatmap.value("retentionColumns").toInt(), 4096);
    EXPECT_FALSE(heatmap.contains("gridWidth"));
    EXPECT_FALSE(heatmap.contains("gridHeight"));
}

TEST(AgentApiCodec, CandleHalfOpenAndPageLimit) {
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> fixture;
    for (qint64 t : {1000, 2000, 3000}) {
        CandleSeriesBuffer::CandleBar b;
        b.timeStartMs = t; b.timeEndMs = t + 1000;
        b.open = b.high = b.low = b.close = 10;
        b.volume = 2; b.isClosed = true; b.seq = t;
        fixture.push_back(b);
    }
    buffer.applyHistory("BTC-USD", 1000, fixture);
    Metadata meta{"s", "BTC-USD", 1, 4000, false, "unknown", false};
    auto first = captureCandles(buffer, "BTC-USD", 1000, 3000, 1000, 1, meta);
    ASSERT_TRUE(first);
    ASSERT_EQ(first->bars.size(), 1);
    EXPECT_EQ(first->bars[0].startMs, 1000);
    EXPECT_EQ(first->nextStartMs, 2000);
    EXPECT_TRUE(first->meta.truncated);
    auto second = captureCandles(buffer, "BTC-USD", *first->nextStartMs, 3000, 1000, 10, meta);
    ASSERT_TRUE(second);
    ASSERT_EQ(second->bars.size(), 1);
    EXPECT_EQ(second->bars[0].startMs, 2000);
    EXPECT_FALSE(second->nextStartMs);
    EXPECT_FALSE(captureCandles(buffer, "BTC-USD", 0, 4000, 60000, 10, meta));
    EXPECT_EQ(candlesJson(*first).value("data").toObject().value("bars").toArray().size(), 1);
}

TEST(AgentApiCodec, BookTopNEmptySidesAndScanBudget) {
    LiveOrderBook book("BTC-USD");
    book.initialize(90, 110, 1);
    const std::vector<BookLevelUpdate> updates{{true, 99, 2}, {true, 98, 3},
                                               {false, 101, 4}, {false, 102, 5}};
    book.applyUpdates(updates, {}, nullptr);
    Metadata meta{"s", "BTC-USD", 1, 1000, false, "unknown", false};
    auto snapshot = captureBook(book, 1, 900, meta);
    ASSERT_EQ(snapshot.bids.size(), 1);
    ASSERT_EQ(snapshot.asks.size(), 1);
    EXPECT_DOUBLE_EQ(*snapshot.bestBid, 99);
    EXPECT_DOUBLE_EQ(*snapshot.bestAsk, 101);
    EXPECT_DOUBLE_EQ(*snapshot.spread, 2);
    EXPECT_FALSE(snapshot.scanLimited);
    EXPECT_EQ(bookJson(snapshot).value("data").toObject().value("band").toArray().size(), 2);
    LiveOrderBook emptySide("BTC-USD");
    emptySide.initialize(90, 110, 1);
    emptySide.applyUpdates(std::vector<BookLevelUpdate>{{false, 100, 1}}, {}, nullptr);
    const auto oneSide = captureBook(emptySide, 20, 900, meta);
    EXPECT_FALSE(oneSide.bestBid);
    EXPECT_FALSE(oneSide.spread);
    EXPECT_TRUE(bookJson(oneSide).value("data").toObject().value("bestBid").isNull());
    emptySide.applyUpdates(std::vector<BookLevelUpdate>{{false, 100, 0}}, {}, nullptr);
    const auto empty = captureBook(emptySide, 20, 900, meta);
    EXPECT_FALSE(empty.bestBid);
    EXPECT_FALSE(empty.bestAsk);
    EXPECT_TRUE(empty.bids.empty());
    EXPECT_TRUE(empty.asks.empty());
    LiveOrderBook wide("BTC-USD");
    wide.initialize(1, 100000, 1);
    wide.applyUpdates(std::vector<BookLevelUpdate>{{true, 2, 1},
                                                   {false, 10, 1}, {false, 100, 1}}, {}, nullptr);
    std::vector<std::pair<uint32_t, double>> bidScratch, askScratch;
    const auto limited = wide.captureDenseNonZero(bidScratch, askScratch, 20, 1);
    EXPECT_TRUE(limited.scanLimited);
    ASSERT_EQ(limited.askLevels.size(), 1u);
    EXPECT_EQ(limited.askLevels.front().first, 9u);
    EXPECT_EQ(limited.askKnownEnd, 64u);
    const auto indexed = captureBook(wide, 20, 900, meta);
    ASSERT_TRUE(indexed.bestBid);
    EXPECT_DOUBLE_EQ(*indexed.bestBid, 2);
}

TEST(AgentApiCodec, TradeTapeRetentionEpochAndSummary) {
    TradeTape tape;
    tape.append({1000, 1, "a", "buy", 10, 2});
    tape.append({2000, 1, "b", "sell", 20, 1});
    tape.append({3000, 1, {}, "unknown", 30, 1});
    Metadata meta{"s", "BTC-USD", 1, 3000, false, "unknown", false};
    auto snapshot = tape.snapshot(meta, 3000, 1);
    EXPECT_EQ(snapshot.summary.count, 3);
    EXPECT_DOUBLE_EQ(snapshot.summary.buyQty, 2);
    EXPECT_DOUBLE_EQ(snapshot.summary.sellQty, 1);
    EXPECT_DOUBLE_EQ(snapshot.summary.unknownQty, 1);
    EXPECT_DOUBLE_EQ(snapshot.summary.deltaQty, 1);
    ASSERT_TRUE(snapshot.summary.vwap);
    EXPECT_DOUBLE_EQ(*snapshot.summary.vwap, 17.5);
    EXPECT_EQ(snapshot.trades.size(), 1);
    EXPECT_EQ(snapshot.trades[0].receivedAtMs, 3000);
    EXPECT_TRUE(snapshot.meta.truncated);
    auto json = tradesJson(snapshot).value("data").toObject();
    EXPECT_EQ(json.value("timeBasis").toString(), "received");
    EXPECT_TRUE(json.value("trades").toArray()[0].toObject().value("eventTimeMs").isNull());
    meta.selectionEpoch = 2;
    EXPECT_EQ(tape.snapshot(meta, 3000, 100).summary.count, 0);
    tape.append({4000, 2, {}, "buy", 10, 1});
    meta.observedAtMs = 4000;
    EXPECT_EQ(tape.snapshot(meta, 3000, 100).summary.count, 1);
    for (int i = 0; i <= 10000; ++i) tape.append({5000 + i, 2, {}, "buy", 10, 1});
    meta.observedAtMs = 15000;
    auto capped = tape.snapshot(meta, 20000, 1000);
    EXPECT_EQ(capped.summary.count, 10000);
    EXPECT_TRUE(capped.retentionLimited);
    meta.observedAtMs = 1000000;
    EXPECT_EQ(tape.snapshot(meta, 60000, 1000).summary.count, 0);
    tape.append({1000000, 2, {}, "sell", 11, 2});
    EXPECT_EQ(tape.snapshot(meta, 900000, 1000).summary.count, 1);
}

TEST(AgentApiCodec, SnapshotQueryValidation) {
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", "startMs=1&endMs=1&timeframeMs=1000"}, "BTC-USD").code, "invalid_range");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", "startMs=1&endMs=2"}, "BTC-USD").code, "missing_parameter");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", "startMs=1&endMs=200&timeframeMs=100"}, "BTC-USD").status, 200);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", "startMs=1&endMs=2&timeframeMs=1000&limit=2001"}, "BTC-USD").code, "invalid_limit");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/book", "levels=201"}, "BTC-USD").code, "invalid_levels");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/trades", "windowMs=900001"}, "BTC-USD").code, "invalid_window");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/trades", "limit=1001"}, "BTC-USD").code, "invalid_limit");
    EXPECT_EQ(validateQuery({"GET", "/api/v1/book", "symbol=ETH-USD"}, "BTC-USD").status, 409);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/book", "levels=1&levels=2"}, "BTC-USD").status, 400);
    RequestParser parser;
    EXPECT_EQ(parser.feed(request("/api/v1/book?levels=1")).kind, ParseResult::Kind::Complete);
}

TEST(AgentApiHeatmap, NewRoutesAndStrictInputKinds) {
    for (const auto &route : {QByteArray("/api/v1/heatmap/settings"), QByteArray("/api/v1/input")}) {
        RequestParser parser;
        EXPECT_EQ(parser.feed("POST " + route + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}").kind, ParseResult::Kind::Complete);
        RequestParser wrongMethod;
        EXPECT_EQ(wrongMethod.feed("GET " + route + " HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
    }
    RequestParser parser;
    EXPECT_EQ(parser.feed("GET /api/v1/heatmap/state HTTP/1.1\r\nHost: localhost\r\n\r\n").kind, ParseResult::Kind::Complete);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/state", "symbol=ETH-USD", {}}, "BTC-USD").status, 409);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/heatmap/state", "bad=1", {}}, "BTC-USD").status, 400);
    for (const char *kind : {"wheel", "dragStart", "dragMove", "dragEnd", "click", "doubleClick"}) {
        for (const char *target : {"chart", "priceAxis", "timeAxis", "volume", "cvd", "rsi", "footer", "header"}) {
            QJsonObject body{{"kind", kind}, {"target", target}, {"x", 10.5}, {"y", 20}, {"modifiers", QJsonArray{"shift", "alt"}}};
            if (QString(kind) == "wheel") body["deltaY"] = -120;
            const auto out = validateControl({"POST", "/api/v1/input", {}, QJsonDocument(body).toJson()}, {});
            EXPECT_EQ(out.status, 200) << kind << " " << target;
            EXPECT_EQ(out.body.input.kind, kind); EXPECT_EQ(out.body.input.target, target);
            EXPECT_EQ(out.body.input.x, 10.5); EXPECT_EQ(out.body.input.modifiers.size(), 2);
        }
    }
    const auto input = [](const char *json) { return validateControl({"POST", "/api/v1/input", {}, json}, {}).status; };
    for (const char *bad : {
        R"({"kind":"wheel","target":"chart","x":1,"y":1})",
        R"({"kind":"wheel","target":"chart","x":1,"y":1,"deltaY":0})",
        R"({"kind":"wheel","target":"chart","x":1,"y":1,"deltaY":1.5})",
        R"({"kind":"wheel","target":"chart","x":1,"y":1,"deltaY":12001})",
        R"({"kind":"click","target":"chart","x":-1,"y":1})",
        R"({"kind":"click","target":"chart","x":"1","y":1})",
        R"({"kind":"click","target":"chart","x":1,"y":1,"deltaY":120})",
        R"({"kind":"click","target":"chart","x":1,"y":1,"modifiers":["shift","shift"]})",
        R"({"kind":"click","target":"chart","x":1,"y":1,"modifiers":["super"]})",
        R"({"kind":"click","target":"chart","x":1,"y":1,"extra":true})",
        R"({"kind":"type","target":"chart","x":1,"y":1})",
        R"({"kind":"click","target":"main","x":1,"y":1})"}) EXPECT_EQ(input(bad), 422) << bad;
}
TEST(AgentApiHeatmap, SettingsPartialTypesAndGradientValidation) {
    const auto check = [](const char *json) { return validateControl({"POST", "/api/v1/heatmap/settings", {}, json}, {}); };
    EXPECT_EQ(check(R"({"manualTick":250,"opacity":0.5})").body.heatmapSettings.size(), 2);
    EXPECT_EQ(check(R"({"opacity":-2})").status, 200); // numeric limits clamp in the settings model
    for (const char *bad : {R"({"tickMode":"AUTO"})", R"({"manualTick":1.5})",
        R"({"opacity":null})", R"({"showTelemetry":1})", R"({"unknown":1})", R"({"palettePreset":"bad"})",
        R"({"bidGradient":[{"position":0,"color":"red"},{"position":1,"color":"#ffffff"}]})",
        R"({"askGradient":[{"position":0.5,"color":"#000000"},{"position":1,"color":"#ffffff"}]})",
        R"({"bidGradient":[]})"}) EXPECT_EQ(check(bad).status, 422) << bad;
}

TEST(AgentApiHeatmap, AutoTickModeIsNeitherAcceptedNorEmitted) {
    for (const char *body : {R"({"tickMode":"auto"})", R"({"tickMode":"manual"})",
                             R"({"minRowPx":2})", R"({"hysteresis":0.25})"}) {
        const auto result = validateControl({"POST", "/api/v1/heatmap/settings", {}, body}, {});
        EXPECT_EQ(result.status, 422) << body;
    }
    for (const char *key : {"tickMode", "minRowPx", "hysteresis"}) {
        EXPECT_FALSE(heatmap::settingsJson({}).contains(key)) << key;
        EXPECT_FALSE(schemaJson()["heatmapSettings"].toObject().contains(key)) << key;
    }
    EXPECT_EQ(validateControl({"POST", "/api/v1/heatmap/settings", {}, R"({"manualTick":500})"}, {}).status, 200);
}

TEST(AgentApiHeatmap, CandleSettingsAreExposedAndValidated) {
    const auto check = [](const char *json) { return validateControl({"POST", "/api/v1/heatmap/settings", {}, json}, {}); };
    const auto valid = check(R"({"candleUpColor":"#2EBD85","candleDownColor":"#F6465D","candleWickColor":"auto","candleBodyOpacity":1,"candleWickWidth":1})");
    ASSERT_EQ(valid.status, 200);
    EXPECT_EQ(valid.body.heatmapSettings.size(), 5);
    for (const char *bad : {R"({"candleUpColor":"green"})", R"({"candleDownColor":"#1234"})",
                            R"({"candleWickColor":"transparent"})", R"({"candleWickWidth":0})",
                            R"({"candleWickWidth":4})", R"({"candleWickWidth":1.5})",
                            R"({"candleBodyOpacity":"100%"})"})
        EXPECT_EQ(check(bad).status, 422) << bad;
}

TEST(AgentApiHeatmap, ProcessOnlySettingsFlagIsStrictAndRemovedFromThePatch) {
    const auto check = [](const char *json) { return validateControl({"POST", "/api/v1/heatmap/settings", {}, json}, {}); };
    auto c = check(R"({"opacity":0.4,"persist":false})");
    ASSERT_EQ(c.status, 200);
    EXPECT_FALSE(c.body.persistHeatmapSettings);
    EXPECT_EQ(c.body.heatmapSettings.size(), 1);
    EXPECT_EQ(c.body.heatmapSettings["opacity"], 0.4);
    EXPECT_TRUE(check(R"({"opacity":0.4})").body.persistHeatmapSettings);
    EXPECT_TRUE(check(R"({"opacity":0.4,"persist":true})").body.persistHeatmapSettings);
    for (const auto *body : {R"({"persist":false})", R"({"opacity":0.4,"persist":0})", R"({"opacity":0.4,"persist":"false"})"})
        EXPECT_EQ(check(body).status, 422);
}

TEST(AgentApiCodec, TradeEvidencePreservesEventTimeSeparatelyFromReceiveWindow) {
    TradeTape tape;
    tape.append({3000, 1, "123", "buy", 10, 2, 1000});
    const auto s = tape.snapshot({"s", "BTC-USD", 1, 3000, false, "unknown", false}, 1000, 100);
    const auto data = tradesJson(s).value("data").toObject();
    ASSERT_EQ(s.trades.size(), 1);
    EXPECT_EQ(data["timeBasis"].toString(), "received");
    EXPECT_EQ(data["trades"].toArray()[0].toObject()["eventTimeMs"].toInteger(), 1000);
}

TEST(AgentApiSnapshots, HundredMillisecondsQueryReadsItsOwnSeries) {
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 100, {{3000, 3100, 10, 10, 10, 10, 1, true, 0, false}});
    const auto snapshot = AgentApi::captureCandles(buffer, "BTC-USD", 0, 10000, 100, 10, {});
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot->bars.size(), 1);
}

TEST(AgentApiControls, FootprintVariantsHaveStrictTypes) {
    const auto check = [](const char* body) { return validateControl({"POST", "/api/v1/layers", {}, body}, std::nullopt); };
    const auto valid = check(R"({"footprintIntensity":"window","footprintCandle":"full","footprintNumbers":false})");
    ASSERT_EQ(valid.status, 200);
    EXPECT_EQ(valid.body.layers.size(), 3);
    EXPECT_EQ(check(R"({"footprintIntensity":"bar"})").status, 200);
    EXPECT_EQ(check(R"({"footprintIntensity":"global"})").status, 422);
    EXPECT_EQ(check(R"({"footprintIntensity":true})").status, 422);
    EXPECT_EQ(check(R"({"footprintCandle":"false"})").status, 422);
    EXPECT_EQ(check(R"({"footprintHollowCandles":true})").status, 422);
    EXPECT_EQ(check(R"({"footprintCandle":"spine","footprintDustNotional":2500})").status, 200);
    EXPECT_EQ(check(R"({"footprintDustNotional":-1})").status, 422);
    EXPECT_EQ(check(R"({"footprintDustNotional":"2500"})").status, 422);
    EXPECT_EQ(check(R"({"footprintNumbers":1})").status, 422);
}

TEST(AgentApiControls, FootprintRowModeLocksTheCurrentViewWithoutANumericOverride) {
    const auto check = [](const char* body) { return validateControl({"POST", "/api/v1/layers", {}, body}, std::nullopt); };
    EXPECT_EQ(check(R"({"footprintRowMode":"fixed"})").status, 200);
    EXPECT_EQ(check(R"({"footprintRowMode":"auto","footprint":false})").status, 200);
    for (const char* invalid : {R"({"footprintRowMode":"manual"})", R"({"footprintRowMode":1})",
                                R"({"footprintRowMode":true})", R"({"footprintRowStep":1})",
                                R"({"footprintRowMode":"fixed","footprintNumbers":0})"})
        EXPECT_EQ(check(invalid).status, 422) << invalid;
    EXPECT_EQ(validateControl({"POST", "/api/v1/heatmap/settings", {}, R"({"footprintRowMode":"fixed"})"},
                              std::nullopt).status, 422);
    const auto mode = schemaJson()["layers"].toObject()["footprintRowMode"].toObject();
    EXPECT_EQ(mode["default"], "auto");
    EXPECT_EQ(mode["values"].toArray(), (QJsonArray{"auto", "fixed"}));
    EXPECT_TRUE(mode["persists"].toBool());
    StateSnapshot state;
    state.footprintSettings = {{"footprintRowMode", "fixed"}, {"footprintRowStep", .125},
                               {"footprintRowReason", "Too many rows. Zoom in or unlock rows"}};
    const auto layers = stateJson(state)["data"].toObject()["layers"].toObject();
    for (auto it = state.footprintSettings.begin(); it != state.footprintSettings.end(); ++it)
        EXPECT_EQ(layers.value(it.key()), it.value());
}

TEST(AgentApiControls, FootprintSourceIsAnUnknownFieldOnBothRoutes) {
    for (const auto* path : {"/api/v1/layers", "/api/v1/heatmap/settings"})
        for (const auto* body : {R"({"footprintSource":"q16"})", R"({"footprintSource":"cells"})", R"({"footprintSource":true})"})
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 422) << path << " " << body;
}

TEST(AgentApiControls, FootprintFillDefaultsToBrightnessAndValidatesBothRoutes) {
    const QJsonArray modes{"brightness", "length", "both"};
    const auto schema = heatmap::settingsSchema()["footprintFill"].toObject();
    EXPECT_EQ(schema["values"].toArray(), modes);
    EXPECT_EQ(schema["default"], "brightness");
    for (const auto* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const auto mode : modes) {
            const auto body = QJsonDocument(QJsonObject{{"footprintFill", mode}}).toJson();
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 200) << path << " " << mode.toString().toStdString();
        }
        for (const auto* body : {R"({"footprintFill":"intensity","footprintNumbers":false})",
                                 R"({"footprintFill":"Length"})", R"({"footprintFill":true})"})
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 422) << path << " " << body;
    }
}

TEST(AgentApiControls, VolumePlacementAndPreferredHeightUseOnlyChartSettings) {
    const auto schema = heatmap::settingsSchema();
    const auto placement = schema["volumePlacement"].toObject();
    EXPECT_EQ(placement["values"].toArray(), (QJsonArray{"overlay", "pane"}));
    EXPECT_EQ(placement["default"], "overlay");
    const auto height = schema["volumePanePx"].toObject();
    EXPECT_EQ(height["default"], 64);
    EXPECT_EQ(height["min"], 24);
    EXPECT_EQ(height["max"], 400);
    const auto check = [](const char *json) {
        return validateControl({"POST", "/api/v1/heatmap/settings", {}, json}, {}).status;
    };
    for (const auto *body : {R"({"volumePlacement":"pane","volumePanePx":135,"showVolumeBars":false})",
                             R"({"volumePlacement":"overlay","volumeBandPercent":31})"})
        EXPECT_EQ(check(body), 200);
    for (const auto *body : {R"({"volumePlacement":"hidden"})", R"({"volumePlacement":true})",
                             R"({"volumePanePx":"64"})", R"({"volumePanePx":51.5})"})
        EXPECT_EQ(check(body), 422);
    EXPECT_EQ(validateControl({"POST", "/api/v1/layers", {}, R"({"volumePlacement":"pane"})"}, {}).status, 422);
}

TEST(AgentApiControls, CvdResetHasExactlyFourModesAndDefaultsToVisibleWindow) {
    const QJsonArray modes{"visible", "day", "week", "session"};
    const auto schema = heatmap::settingsSchema()["cvdReset"].toObject();
    EXPECT_EQ(schema["values"].toArray(), modes);
    EXPECT_EQ(schema["default"].toString(), "visible");
    for (const auto* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const auto mode : modes) {
            const auto body = QJsonDocument(QJsonObject{{"cvdReset", mode}}).toJson();
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 200) << mode.toString().toStdString();
        }
        for (const auto* mode : {"utcDay", "tpoSession", "none", "Day", "month", ""}) {
            const auto body = QJsonDocument(QJsonObject{{"cvdReset", mode}}).toJson();
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 422) << mode;
        }
    }
}

TEST(AgentApiControls, CvdKnobsValidateBothRoutesAtomically) {
    for (const auto* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const auto* body : {R"({"cvdStripPx":0,"cvdReset":"day","cvdStyle":"line","cvdFillAnchor":"auto"})",
                                R"({"cvdStripPx":128,"cvdReset":"visible","cvdStyle":"area","cvdFillAnchor":"edge"})",
                                R"({"cvdReset":"session","cvdFillAnchor":"none"})", R"({"flowFooter":true})", R"({"flowFooter":false})"})
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 200);
        for (const auto* body : {R"({"cvdStripPx":1.5})", R"({"cvdStripPx":true})",
                                R"({"cvdReset":"none"})", R"({"cvdReset":"utcDay"})", R"({"cvdReset":1})",
                                R"({"flowFooter":1})", R"({"flowFooter":"true"})", R"({"cvdStyle":"bars"})", R"({"cvdStyle":false})",
                                R"({"cvdFillAnchor":"outside"})", R"({"cvdFillAnchor":false})"})
            EXPECT_EQ(validateControl({"POST", path, {}, body}, std::nullopt).status, 422);
    }
}

namespace {
ControlValidation postControl(const char* path, const QJsonObject& body) {
    return validateControl({"POST", path, {}, QJsonDocument(body).toJson(QJsonDocument::Compact)}, std::nullopt);
}
// The settings POST path: validateControl, then the store's patch (what the settings model applies).
// Returns the stored value, or nothing when the request is rejected.
std::optional<QJsonValue> postSetting(const QString& key, const QJsonValue& value) {
    const auto valid = postControl("/api/v1/heatmap/settings", {{key, value}});
    if (valid.status != 200) return std::nullopt;
    heatmap::HeatmapChartSettings settings;
    if (!heatmap::applySettingsPatch(settings, valid.body.heatmapSettings).isEmpty()) return std::nullopt;
    return heatmap::settingsJson(settings).value(key);
}
bool layerAccepted(const QString& key, const QJsonValue& value) {
    return postControl("/api/v1/layers", {{key, value}}).status == 200;
}
} // namespace

TEST(AgentApiSchema, RouteIsAReadOnlyGetWithoutParameters) {
    RequestParser get;
    const auto parsed = get.feed("GET /api/v1/schema HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_EQ(parsed.kind, ParseResult::Kind::Complete);
    EXPECT_EQ(validateQuery(parsed.request, "BTC-USD").status, 200);
    RequestParser post;
    EXPECT_EQ(post.feed("POST /api/v1/schema HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}").status, 405);
    RequestParser body;
    EXPECT_EQ(body.feed("GET /api/v1/schema HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\n{}").status, 400);
    // The schema does not depend on the symbol, so the symbol guard does not apply: any parameter is refused.
    EXPECT_EQ(validateQuery({"GET", "/api/v1/schema", "symbol=BTC-USD"}, "BTC-USD").status, 400);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/schema", "symbol=ETH-USD"}, "BTC-USD").status, 400);
}

TEST(AgentApiSchema, SettingsSchemaListsExactlyTheAcceptedKeysAndRoundTripsThem) {
    const auto settings = schemaJson()["heatmapSettings"].toObject();
    EXPECT_EQ(settings.keys(), heatmap::settingsJson({}).keys());
    for (const char* key : {"manualTick", "crossfadeMs", "showBandEdges", "palettePreset",
             "bidGradient", "askGradient", "sensitivityMin", "sensitivityMax", "opacity", "smoothZoomOut", "gpuCapBytes",
             "uploadBudgetBytes", "prefetchTiles", "liveMinIntervalMs", "showTelemetry", "showTrades", "tradesAboveCandles", "showPriceLine", "crosshair",
             "tradeMinNotional", "bubblePlacement", "bubblesOverFootprint", "paperPositionStyle",
             "skipStockWeekends", "showStockSessions", "stockPremarketColor", "stockPremarketOpacity", "stockAfterHoursColor", "stockAfterHoursOpacity",
             "stockOvernightColor", "stockOvernightOpacity", "timeZoneId", "showLabels", "labelCurrency", "labelCurrencySymbol",
             "textMinPx", "textMaxPx", "textPadPx", "candleUpColor", "candleDownColor", "candleWickColor", "candleBodyOpacity",
             "candleWickWidth", "candleBodyFraction", "candleMaxBodyPx", "showVolumeBars", "volumeBandPercent", "volumeOpacity",
             "volumePlacement", "volumePanePx", "volumeUpColor", "volumeDownColor", "volumeConnected", "volumeCustomWidth", "volumeBodyFraction", "volumeMaxBodyPx",
             "flowFooter", "footerMode", "paneOrder", "rsiStripPx", "cvdStripPx", "cvdReset", "cvdStyle", "cvdFillAnchor", "footprintFill", "footprintIntensity", "footprintCandle",
             "footprintDustNotional", "footprintNumbers", "extendHeatmap", "showLadder", "ladderWidthPx", "showWallRadar", "wallMultiple",
             "candleStyle"})
        EXPECT_TRUE(settings.contains(key)) << key;
    // Raised by another key's value at the defaults (textMinPx 13, sensitivityMin 0.05), as their descriptions say.
    const QMap<QString, double> dependentMin{{"textMaxPx", 13}, {"sensitivityMax", 0.1}};
    for (auto it = settings.begin(); it != settings.end(); ++it) {
        const QString key = it.key();
        const auto e = it->toObject();
        const auto type = e["type"].toString();
        SCOPED_TRACE(key.toStdString());
        EXPECT_FALSE(e["description"].toString().isEmpty());
        EXPECT_TRUE(e["persists"].toBool());
        EXPECT_EQ(postSetting(key, e["default"]), e["default"]);
        EXPECT_FALSE(postSetting(key, QJsonValue::Null).has_value()); // wrong type
        if (type == "boolean") {
            EXPECT_EQ(postSetting(key, !e["default"].toBool()), QJsonValue(!e["default"].toBool()));
            EXPECT_FALSE(postSetting(key, 1).has_value());
        } else if (type == "integer" || type == "number") {
            EXPECT_FALSE(postSetting(key, "1").has_value());
            const bool rejected = e["outOfRange"] == "rejected";
            ASSERT_TRUE(rejected || e["outOfRange"] == "clamped");
            for (const char* end : {"min", "max"}) {
                if (e[end].isNull()) continue;
                const double bound = e[end].toDouble();
                const double outside = QLatin1String(end) == QLatin1String("min") ? bound - 1 : bound + 1;
                const auto atBound = postSetting(key, bound);
                const auto beyond = postSetting(key, outside);
                ASSERT_TRUE(atBound.has_value()) << end;
                if (QLatin1String(end) == QLatin1String("min") && dependentMin.contains(key)) {
                    EXPECT_EQ(atBound->toDouble(), dependentMin[key]);
                    EXPECT_EQ(beyond.value_or(QJsonValue()).toDouble(), dependentMin[key]);
                    continue;
                }
                EXPECT_EQ(atBound->toDouble(), bound) << end;
                if (rejected) EXPECT_FALSE(beyond.has_value()) << end;
                else EXPECT_EQ(beyond.value_or(QJsonValue()).toDouble(), bound) << end;
            }
            if (type == "integer") EXPECT_FALSE(postSetting(key, e["default"].toDouble() + 0.5).has_value());
        } else if (type == "enum" || type == "color") {
            for (const QJsonValue v : e["values"].toArray()) EXPECT_EQ(postSetting(key, v), v) << v.toString().toStdString();
            EXPECT_FALSE(postSetting(key, "__unlisted__").has_value());
            if (type == "enum") EXPECT_FALSE(e["values"].toArray().isEmpty());
            if (type == "color") {
                EXPECT_EQ(postSetting(key, "#123456"), QJsonValue("#123456"));
                EXPECT_FALSE(postSetting(key, "#12345").has_value());
            }
        } else {
            ASSERT_EQ(type, "gradient");
            EXPECT_FALSE(postSetting(key, QJsonArray{}).has_value());
        }
    }
    for (const auto* path : {"/api/v1/heatmap/settings", "/api/v1/layers"})
        EXPECT_EQ(postControl(path, {{"notASetting", true}}).status, 422) << path;
}

TEST(AgentApiSchema, LayersSchemaListsExactlyTheAcceptedKeys) {
    const auto schema = schemaJson();
    const auto layers = schema["layers"].toObject();
    const auto settings = schema["heatmapSettings"].toObject();
    QStringList expected{"heatmap", "candles", "footprint", "profiles", "profileMeasure", "profileSquares", "profileSession",
                         "profileNaked", "ladder", "wallRadar",
                         "tpoTheme", "tpoPreset", "flowFooter", "cvdStripPx", "cvdReset", "cvdStyle", "cvdFillAnchor",
                         "footprintFill", "footprintIntensity", "footprintCandle", "footprintDustNotional", "footprintNumbers",
                         "footprintRowMode"};
    expected.sort();
    EXPECT_EQ(layers.keys(), expected);
    for (auto it = layers.begin(); it != layers.end(); ++it) {
        const QString key = it.key();
        const auto e = it->toObject();
        SCOPED_TRACE(key.toStdString());
        EXPECT_FALSE(e["description"].toString().isEmpty());
        EXPECT_TRUE(e["persists"].isBool());
        EXPECT_TRUE(layerAccepted(key, e["default"]));
        // A layers key that is a chart setting reports that setting's own definition.
        if (settings.contains(key)) EXPECT_EQ(e, settings[key].toObject());
        const auto type = e["type"].toString();
        if (type == "boolean") {
            EXPECT_TRUE(layerAccepted(key, true));
            EXPECT_TRUE(layerAccepted(key, false));
            EXPECT_FALSE(layerAccepted(key, 1));
        } else if (type == "enum") {
            for (const QJsonValue v : e["values"].toArray()) EXPECT_TRUE(layerAccepted(key, v)) << v.toString().toStdString();
            EXPECT_FALSE(layerAccepted(key, "__unlisted__"));
            EXPECT_FALSE(layerAccepted(key, true));
        } else {
            ASSERT_TRUE(type == "integer" || type == "number");
            if (!e["min"].isNull()) EXPECT_TRUE(layerAccepted(key, e["min"]));
            if (!e["max"].isNull()) EXPECT_TRUE(layerAccepted(key, e["max"]));
        }
    }
    EXPECT_EQ(postControl("/api/v1/layers", {{"notALayer", true}}).code, "invalid_field");
}

// Independent of the definition table: each key's field is named here by hand. A valid
// non-default value goes through the POST path and must change exactly that field
// (plus the documented cross-key limits), so a wrong member pointer or a collateral write fails.
TEST(AgentApiSchema, EachSettingKeyWritesOnlyItsOwnField) {
    using S = heatmap::HeatmapChartSettings;
    constexpr uint64_t MiB = 1ull << 20;
    struct Case { const char* key; QJsonValue value; std::function<void(S&)> expect; };
    const QJsonArray grad1{QJsonObject{{"position", 0}, {"color", "#111111"}}, QJsonObject{{"position", 1}, {"color", "#222222"}}};
    const QJsonArray grad2{QJsonObject{{"position", 0}, {"color", "#333333"}}, QJsonObject{{"position", 1}, {"color", "#444444"}}};
    const std::vector<Case> cases{
        {"manualTick", 250, [](S& s) { s.manualTick = 250; }},
        {"crossfadeMs", 300, [](S& s) { s.crossfadeMs = 300; }},
        {"showBandEdges", true, [](S& s) { s.showBandEdges = true; }},
        {"palettePreset", "Fire", [](S& s) { s.palettePreset = "Fire"; }},
        {"bidGradient", grad1, [](S& s) { s.bidGradient = {{0, "#111111"}, {1, "#222222"}}; }},
        {"askGradient", grad2, [](S& s) { s.askGradient = {{0, "#333333"}, {1, "#444444"}}; }},
        {"sensitivityMin", 0.1, [](S& s) { s.sensitivityMin = 0.1; }},
        {"sensitivityMax", 70, [](S& s) { s.sensitivityMax = 70; }},
        {"opacity", 0.5, [](S& s) { s.opacity = 0.5; }},
        {"smoothZoomOut", true, [](S& s) { s.smoothZoomOut = true; }},
        {"gpuCapBytes", qint64(512 * MiB), [&](S& s) { s.gpuCapBytes = 512 * MiB; }},
        {"uploadBudgetBytes", qint64(16 * MiB), [&](S& s) { s.uploadBudgetBytes = 16 * MiB; }},
        {"prefetchTiles", 3, [](S& s) { s.prefetchTiles = 3; }},
        {"liveMinIntervalMs", 1000, [](S& s) { s.liveMinIntervalMs = 1000; }},
        {"showTelemetry", true, [](S& s) { s.showTelemetry = true; }},
        {"showTrades", true, [](S& s) { s.showTrades = true; }},
        {"tradesAboveCandles", false, [](S& s) { s.tradesAboveCandles = false; }},
        {"showPriceLine", false, [](S& s) { s.showPriceLine = false; }},
        {"crosshair", false, [](S& s) { s.crosshair = false; }},
        {"tradeMinNotional", 1000, [](S& s) { s.tradeMinNotional = 1000; }},
        {"bubblePlacement", "slot", [](S& s) { s.bubblePlacement = "slot"; }},
        {"bubblesOverFootprint", "dim", [](S& s) { s.bubblesOverFootprint = "dim"; }},
        {"paperPositionStyle", "band", [](S& s) { s.paperPositionStyle = "band"; }},
        {"skipStockWeekends", false, [](S& s) { s.skipStockWeekends = false; }},
        {"showStockSessions", false, [](S& s) { s.showStockSessions = false; }},
        {"stockPremarketColor", "#135790", [](S& s) { s.stockPremarketColor = "#135790"; }},
        {"stockPremarketOpacity", 0.2, [](S& s) { s.stockPremarketOpacity = 0.2; }},
        {"stockAfterHoursColor", "#246801", [](S& s) { s.stockAfterHoursColor = "#246801"; }},
        {"stockAfterHoursOpacity", 0.3, [](S& s) { s.stockAfterHoursOpacity = 0.3; }},
        {"stockOvernightColor", "#975310", [](S& s) { s.stockOvernightColor = "#975310"; }},
        {"stockOvernightOpacity", 0.4, [](S& s) { s.stockOvernightOpacity = 0.4; }},
        {"timeZoneId", "Asia/Kathmandu", [](S& s) { s.timeZoneId = "Asia/Kathmandu"; }},
        {"showLabels", false, [](S& s) { s.showLabels = false; }},
        {"labelCurrency", "asset", [](S& s) { s.labelCurrency = "asset"; }},
        {"labelCurrencySymbol", true, [](S& s) { s.labelCurrencySymbol = true; }},
        {"textMinPx", 12, [](S& s) { s.textMinPx = 12; }},
        {"textMaxPx", 20, [](S& s) { s.textMaxPx = 20; }},
        {"textPadPx", 3, [](S& s) { s.textPadPx = 3; }},
        {"candleUpColor", "#112233", [](S& s) { s.candleUpColor = "#112233"; }},
        {"candleDownColor", "#445566", [](S& s) { s.candleDownColor = "#445566"; }},
        {"candleWickColor", "#778899", [](S& s) { s.candleWickColor = "#778899"; }},
        {"candleBodyOpacity", 0.5, [](S& s) { s.candleBodyOpacity = 0.5; }},
        {"candleWickWidth", 2, [](S& s) { s.candleWickWidth = 2; }},
        {"candleBodyFraction", 0.5, [](S& s) { s.candleBodyFraction = 0.5; }},
        {"candleMaxBodyPx", 40, [](S& s) { s.candleMaxBodyPx = 40; }},
        {"showVolumeBars", false, [](S& s) { s.showVolumeBars = false; }},
        {"volumePlacement", "pane", [](S& s) { s.volumePlacement = "pane"; }},
        {"volumePanePx", 123, [](S& s) { s.volumePanePx = 123; }},
        {"volumeBandPercent", 30, [](S& s) { s.volumeBandPercent = 30; }},
        {"volumeUpColor", "#123456", [](S& s) { s.volumeUpColor = "#123456"; }},
        {"volumeDownColor", "#abcdef", [](S& s) { s.volumeDownColor = "#abcdef"; }},
        {"volumeConnected", false, [](S& s) { s.volumeConnected = false; }},
        {"volumeCustomWidth", true, [](S& s) { s.volumeCustomWidth = true; }},
        {"volumeBodyFraction", 0.6, [](S& s) { s.volumeBodyFraction = 0.6; }},
        {"volumeMaxBodyPx", 84, [](S& s) { s.volumeMaxBodyPx = 84; }},
        {"volumeOpacity", 0.8, [](S& s) { s.volumeOpacity = 0.8; }},
        {"flowFooter", true, [](S& s) { s.flowFooter = true; }},
        {"footerMode", "adaptive", [](S& s) { s.footerMode = "adaptive"; }},
        {"paneOrder", "rsi,volume,cvd", [](S& s) { s.paneOrder = "rsi,volume,cvd"; }},
        {"rsiStripPx", 84, [](S& s) { s.rsiStripPx = 84; }},
        {"cvdStripPx", 96, [](S& s) { s.cvdStripPx = 96; }},
        {"cvdReset", "week", [](S& s) { s.cvdReset = "week"; }},
        {"cvdStyle", "area", [](S& s) { s.cvdStyle = "area"; }},
        {"cvdFillAnchor", "edge", [](S& s) { s.cvdFillAnchor = "edge"; }},
        {"footprintFill", "both", [](S& s) { s.footprintFill = "both"; }},
        {"footprintIntensity", "window", [](S& s) { s.footprintIntensity = "window"; }},
        {"footprintCandle", "full", [](S& s) { s.footprintCandle = "full"; }},
        {"footprintDustNotional", 100, [](S& s) { s.footprintDustNotional = 100; }},
        {"footprintNumbers", false, [](S& s) { s.footprintNumbers = false; }},
        {"extendHeatmap", true, [](S& s) { s.extendHeatmap = true; }},
        {"showLadder", true, [](S& s) { s.showLadder = true; }},
        {"ladderWidthPx", 180, [](S& s) { s.ladderWidthPx = 180; }},
        {"showWallRadar", true, [](S& s) { s.showWallRadar = true; }},
        {"wallMultiple", 6, [](S& s) { s.wallMultiple = 6; }},
        {"profileSquares", "30m", [](S& s) { s.profileSquares = "30m"; }},
        {"profileSession", "sessions", [](S& s) { s.profileSession = "sessions"; }},
        {"profileNaked", "all", [](S& s) { s.profileNaked = "all"; }},
        {"candleStyle", "hollow", [](S& s) { s.candleStyle = "hollow"; }},
    };
    // Documented cross-key limits: each also changes the named other field.
    const std::vector<Case> crossKey{
        {"textMaxPx", 10, [](S& s) { s.textMaxPx = s.textMinPx; }},
        {"sensitivityMax", 1e-9, [](S& s) { s.sensitivityMax = 2 * s.sensitivityMin; }},
        {"gpuCapBytes", qint64(MiB), [&](S& s) { s.gpuCapBytes = MiB; s.uploadBudgetBytes = MiB; }},
        {"manualTick", 300, [](S& s) { s.manualTick = 500; }}, // raised to the next 1/2/2.5/5 x 10^k preset
    };
    QStringList listed;
    for (const auto& c : cases) listed << c.key;
    listed.sort();
    EXPECT_EQ(listed, schemaJson()["heatmapSettings"].toObject().keys()); // a new key needs a case here
    for (const auto* list : {&cases, &crossKey}) {
        for (const auto& c : *list) {
            SCOPED_TRACE(c.key);
            const auto valid = postControl("/api/v1/heatmap/settings", {{c.key, c.value}});
            ASSERT_EQ(valid.status, 200) << valid.message.toStdString();
            S actual;
            ASSERT_TRUE(heatmap::applySettingsPatch(actual, valid.body.heatmapSettings).isEmpty());
            S expected;
            c.expect(expected);
            EXPECT_FALSE(expected == S{}); // the case really changes something
            EXPECT_TRUE(actual == expected) << QJsonDocument(heatmap::settingsJson(actual)).toJson().toStdString();
        }
    }
}

TEST(AgentApiSchema, TogglingCustomVolumeWidthPreservesBothSetsOfWidths) {
    heatmap::HeatmapChartSettings settings;
    settings.candleBodyFraction = 0.4;
    settings.candleMaxBodyPx = 7;
    settings.volumeBodyFraction = 0.9;
    settings.volumeMaxBodyPx = 109;
    auto expected = settings;
    for (bool enabled : {true, false, true}) {
        ASSERT_TRUE(heatmap::applySettingsPatch(settings, {{"volumeCustomWidth", enabled}}).isEmpty());
        expected.volumeCustomWidth = enabled;
        EXPECT_EQ(settings, expected);
    }
}

// Clamp outcomes for struct states no patch can produce; pinned as decisions of the table refactor.
TEST(AgentApiSchema, ClampDecisionsForStatesAPatchCannotProduce) {
    using S = heatmap::HeatmapChartSettings;
    S dust;
    dust.footprintDustNotional = -5;
    heatmap::clampSettings(dust);
    EXPECT_EQ(dust.footprintDustNotional, 0); // clamped to the table minimum (it was left negative before)
    for (double bad : {std::nan(""), std::numeric_limits<double>::infinity()}) {
        dust.footprintDustNotional = bad;
        heatmap::clampSettings(dust);
        EXPECT_EQ(dust.footprintDustNotional, 2500); // non-finite falls back to the default
    }
    S budgets;
    budgets.gpuCapBytes = std::numeric_limits<uint64_t>::max();
    budgets.uploadBudgetBytes = std::numeric_limits<uint64_t>::max();
    ASSERT_TRUE(heatmap::applySettingsPatch(budgets, {{"opacity", 0.5}}).isEmpty());
    EXPECT_EQ(budgets.gpuCapBytes, 4096ull << 20); // clamps high, as clampSettings alone did (a patch used to wrap to the minimum)
    EXPECT_EQ(budgets.uploadBudgetBytes, 128ull << 20);
}

TEST(AgentApiProfiles, ReadOnlyActiveSymbolRoute) {
    RequestParser parser;
    const auto parsed = parser.feed("GET /api/v1/profiles?symbol=BTC-USD HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_EQ(parsed.kind, ParseResult::Kind::Complete);
    EXPECT_EQ(validateQuery(parsed.request, "BTC-USD").status, 200);
    EXPECT_EQ(validateQuery(parsed.request, "ETH-USD").status, 409);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/profiles", "guess=true"}, "BTC-USD").status, 400);
    RequestParser write;
    EXPECT_EQ(write.feed("POST /api/v1/profiles HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
}

// The candle style (the header's Candles menu): a saved chart setting on the settings route,
// three values, candle by default.
TEST(AgentApiSchema, CandleStyleIsASavedChoiceOfThreeStyles) {
    using namespace AgentApi;
    const auto post = [](const QByteArray& body) {
        return validateControl({"POST", "/api/v1/heatmap/settings", {}, body}, std::nullopt);
    };
    for (const char* style : {"candle", "hollow", "line"})
        EXPECT_EQ(post(QByteArray(R"({"candleStyle":")") + style + "\"}").status, 200) << style;
    EXPECT_EQ(post(R"({"candleStyle":"Hollow"})").status, 422);
    EXPECT_EQ(post(R"({"candleStyle":1})").status, 422);
    const auto e = schemaJson()["heatmapSettings"].toObject()["candleStyle"].toObject();
    EXPECT_EQ(e["default"].toString(), "candle");
    EXPECT_TRUE(e["persists"].toBool());
    EXPECT_EQ(postSetting("candleStyle", "line"), QJsonValue("line"));
}

TEST(AgentApiProfiles, ValidatesAndDescribesLayerControls) {
    using namespace AgentApi;
    const auto post = [](const QByteArray& body) { return validateControl({"POST", "/api/v1/layers", {}, body}, std::nullopt); };
    EXPECT_EQ(post(R"({"profiles":true,"profileMeasure":"volume"})").status, 200);
    EXPECT_EQ(post(R"({"profileMeasure":"time"})").status, 200);
    EXPECT_EQ(post(R"({"profiles":1})").status, 422);
    EXPECT_EQ(post(R"({"profileMeasure":"letters"})").status, 422);
    const auto schema = schemaJson()["layers"].toObject();
    EXPECT_FALSE(schema["profiles"].toObject()["default"].toBool(true));
    EXPECT_EQ(schema["profileMeasure"].toObject()["default"].toString(), "time");
    EXPECT_TRUE(isLayerKey("profileMeasure", LayerKeyKind::ProfileLook));
    EXPECT_FALSE(isLayerKey("profileMeasure", LayerKeyKind::TpoLook));
    // The MP squares and session are saved chart settings, readable and settable as layers keys.
    EXPECT_EQ(post(R"({"profileSquares":"30m","profileSession":"week"})").status, 200);
    EXPECT_EQ(post(R"({"profileSession":"month"})").status, 200);
    EXPECT_EQ(post(R"({"profileSquares":"20m"})").status, 422);
    EXPECT_EQ(post(R"({"profileSession":"sessions"})").status, 200) << "Asia, London, New York back to back";
    EXPECT_EQ(post(R"({"profileSession":"london"})").status, 422) << "one session type at a time: the split, not one city";
    EXPECT_EQ(schema["profileSquares"].toObject()["default"].toString(), "15m");
    EXPECT_EQ(schema["profileSession"].toObject()["default"].toString(), "day");
    EXPECT_TRUE(schema["profileSquares"].toObject()["persists"].toBool());
    EXPECT_TRUE(isLayerKey("profileSquares", LayerKeyKind::Setting));
    EXPECT_TRUE(isLayerKey("profileSession", LayerKeyKind::Setting));
    // Naked levels: a saved setting too, off by default.
    EXPECT_EQ(post(R"({"profileNaked":"poc"})").status, 200);
    EXPECT_EQ(post(R"({"profileNaked":"all"})").status, 200);
    EXPECT_EQ(post(R"({"profileNaked":true})").status, 422);
    EXPECT_EQ(schema["profileNaked"].toObject()["default"].toString(), "off");
    EXPECT_TRUE(schema["profileNaked"].toObject()["persists"].toBool());
    EXPECT_TRUE(isLayerKey("profileNaked", LayerKeyKind::Setting));
}

TEST(AgentApiSnapshots, LiveTradeIdsKeepTheirPositionsCoverageAndProvenanceAcrossPages) {
    using Slot = CandleSeriesBuffer::Slot;
    using Coverage = sentinel::marketdata::TickCoverage;
    constexpr qint64 step = 100'000;
    constexpr qint64 t = 1'812'345'678'123;
    CandleSeriesBuffer buffer;
    const std::array slotsIn{
        Slot{10, 100, 99, 0, false, true, Slot::Prices{1001, 1099, t, 900001, 900004, 900000, 900003},
             99'000'000, Coverage::Incomplete},
        Slot{12, 100, 98, 1, true, false, Slot::Prices{1200, 1297, t - 23, 900003, 900006, 900001, 900002},
             98'000'000, Coverage::Conflict},
        Slot{13, 100, 1, 0, true, false, Slot::Prices{1300, 1300, t + 19, 900001, 900001, 900001, 900001},
             100, Coverage::Forming}};
    CandleSeriesBuffer::TickWindow window{CandleSeriesBuffer::IdRange{1001, 1300}};
    window.generation = 11;
    window.revision = 32;
    window.stream = "live";
    ASSERT_TRUE(buffer.updateObservedTicks(100, window, slotsIn, {}, true));
    Metadata meta;
    meta.symbol = instrument::liveBtc;
    const auto page = [&](qint64 start, qint64 end, int limit) {
        auto snapshot = captureCandles(buffer, meta.symbol, start, end, step, limit, meta);
        EXPECT_TRUE(snapshot);
        return snapshot ? candlesJson(*snapshot)["data"].toObject() : QJsonObject{};
    };
    const auto first = page(0, 14 * step, 1);
    EXPECT_EQ(first["nextStartMs"].toInteger(), 12 * step);
    EXPECT_EQ(first["axis"].toString(), "tradeIds");
    EXPECT_EQ(first["product"].toString(), "BTC-USD");
    EXPECT_EQ(first["unitsPerTradeId"].toInt(), 1000);
    EXPECT_EQ(first["ticks"].toInt(), 100);
    EXPECT_FALSE(first.contains("unitsPerExecution"));
    EXPECT_EQ(first["generation"].toString(), "11");
    EXPECT_EQ(first["revision"].toString(), "32");
    EXPECT_EQ(first["stream"].toString(), "live");
    const auto a = first["bars"].toArray().at(0).toObject();
    EXPECT_EQ(a["coverage"].toString(), "partial");
    EXPECT_EQ(a["observed"].toInt(), 99);
    EXPECT_EQ(a["expected"].toInt(), 100);
    EXPECT_FALSE(a["firstPresent"].toBool(true));
    EXPECT_TRUE(a["lastPresent"].toBool());
    EXPECT_EQ(a["exchangeMs"].toInteger(), t);
    EXPECT_FALSE(a["closed"].toBool(true));
    const auto empty = page(11 * step, 12 * step, 1);
    EXPECT_EQ(empty["ticks"].toInt(), 100);
    EXPECT_TRUE(empty["bars"].toArray().isEmpty());
    EXPECT_TRUE(empty["nextStartMs"].isNull());
    const auto rest = page(first["nextStartMs"].toInteger(), 14 * step, 5)["bars"].toArray();
    ASSERT_EQ(rest.size(), 2);
    EXPECT_EQ(rest.at(0)["coverage"].toString(), "conflict");
    EXPECT_EQ(rest.at(0)["conflicts"].toInt(), 1);
    EXPECT_EQ(rest.at(0)["exchangeMs"].toInteger(), t - 23);
    EXPECT_EQ(rest.at(1)["coverage"].toString(), "forming");
    EXPECT_FALSE(captureCandles(buffer, meta.symbol, 0, 14 * step, 10'000, 10, meta));
    ViewportSnapshot view;
    view.meta = meta;
    view.candleTimeframeMs = step;
    const auto data = viewportJson(view)["data"].toObject();
    for (const auto* field : {"axis", "product", "unitsPerTradeId", "ticks"})
        EXPECT_EQ(data[field], first[field]) << field;
    EXPECT_FALSE(data.contains("unitsPerExecution"));
    const auto query = "symbol=TICK:LIVE:BTC-USD&startMs=1&endMs=999999&timeframeMs=100000";
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", query}, meta.symbol).status, 200);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", query}, "BTC-USD").status, 409);
    EXPECT_EQ(validateControl({"POST", "/api/v1/symbol", {}, R"({"symbol":"TICK:LIVE:BTC-USD"})"}, {}).status, 422);
}

TEST(AgentApiSnapshots, MaxLivePageFitsTheExistingResponseCeiling) {
    CandleSnapshot page;
    page.meta.symbol = instrument::liveBtc;
    page.meta.ticks = TickSource{"syncing", UINT64_MAX, UINT64_MAX};
    page.timeframeMs = 1'000'000;
    for (int i = 0; i < 2000; ++i) {
        const auto end = 9'007'151'254'000'000LL - i * page.timeframeMs;
        CandleRow row{end - page.timeframeMs, end, 999999999999.1234, 9999999999999.123,
                      99999999999.123456, 999999999999.1234, 12345678901.123456, false, 0, 1'797'555'555'123};
        row.ticks = {998, 1000, 1, 1, sentinel::marketdata::TickCoverage::Conflict, false, false};
        page.bars.push_back(row);
    }
    const auto bytes = jsonBytes(candlesJson(page));
    EXPECT_LT(bytes.size(), 1024 * 1024);
    EXPECT_EQ(QJsonDocument::fromJson(bytes).object()["data"].toObject()["bars"].toArray().size(), 2000);
}

TEST(AgentApiSnapshots, LiveOneBtcGroupsKeepExactAmountsCountsIdsAndTimesAcrossPages) {
    using Map = chart::LiveVolumeMap;
    using Closed = sentinel::marketdata::VolumeGroupState;
    using HourState = sentinel::marketdata::VolumeHourState;
    constexpr qint64 hour = 1'577'923'200'000, unit = Map::unit;
    const auto group = [&](uint32_t index, uint64_t first, uint32_t fills, int64_t satoshis, Closed state) {
        Map::Group g;
        g.hourMs = hour;
        g.index = index;
        g.fills = fills;
        g.firstId = first;
        g.lastId = first + fills - 1;
        g.firstMs = hour + 900 + index;
        g.lastMs = hour + 400 + index; // the last id is stamped earlier: both are reported as they are
        g.open = g.close = 7'000'000;
        g.high = 7'000'100;
        g.low = 6'999'900;
        g.satoshis = satoshis;
        g.state = state;
        return g;
    };
    const std::vector<Map::Group> groups{group(0, 4'000'000, 100'000, 100'000'000, Closed::Threshold),
                                         group(1, 4'100'000, 1, 240'000'000, Closed::Threshold),
                                         group(2, 4'100'001, 1, 99'999'999, Closed::Forming)};
    Map::Hour earlier, current;
    earlier.hourMs = hour - 3'600'000;
    earlier.state = HourState::Unproved;
    earlier.firstId = earlier.lastId = 3'999'999;
    current.hourMs = hour;
    current.state = HourState::Live;
    current.groups = 3;
    current.firstId = 4'000'000;
    current.lastId = 4'100'001;
    current.verifiedThrough = 4'100'001;
    CandleSeriesBuffer buffer;
    const Map::Delta hours[] = {{earlier, false, 0, 0, {}}, {current, false, 0, 0, groups}};
    ASSERT_TRUE(buffer.updateVolume({11, 32, "live", 2, 3, false}, hours, true));
    const qint64 first = buffer.volumeMap()->firstSlot() * unit;
    Metadata meta;
    meta.symbol = instrument::liveBtcVolume;
    const auto page = [&](qint64 start, qint64 end, int limit) {
        auto snapshot = captureCandles(buffer, meta.symbol, start, end, unit, limit, meta);
        EXPECT_TRUE(snapshot);
        return snapshot ? candlesJson(*snapshot)["data"].toObject() : QJsonObject{};
    };
    const auto one = page(first, first + 3 * unit, 1);
    EXPECT_EQ(one["nextStartMs"].toInteger(), first + unit);
    EXPECT_EQ(one["axis"].toString(), "volumeGroups");
    EXPECT_EQ(one["interval"].toString(), "1 BTC");
    EXPECT_EQ(one["product"].toString(), "BTC-USD");
    EXPECT_EQ(one["satoshisPerGroup"].toInteger(), 100'000'000);
    EXPECT_EQ(one["unitsPerSlot"].toInteger(), unit);
    EXPECT_EQ(one["groups"].toInt(), 3);
    EXPECT_EQ(one["separators"].toInt(), 0);
    EXPECT_EQ(one["retainedGroups"].toInt(), 3);
    EXPECT_FALSE(one["cropped"].toBool(true));
    EXPECT_EQ(one["generation"].toString(), "11");
    EXPECT_EQ(one["revision"].toString(), "32");
    EXPECT_EQ(one["stream"].toString(), "live");
    // A slot has no execution count, trade id divisor or duration, so none is offered.
    for (const auto* absent : {"unitsPerExecution", "unitsPerTradeId", "ticks"}) EXPECT_FALSE(one.contains(absent)) << absent;
    const auto a = one["bars"].toArray().at(0).toObject();
    EXPECT_EQ(a["state"].toString(), "threshold");
    EXPECT_EQ(a["trades"].toInteger(), 100'000); // above 65,535
    EXPECT_EQ(a["satoshis"].toInteger(), 100'000'000);
    EXPECT_EQ(a["firstTradeId"].toString(), "4000000");
    EXPECT_EQ(a["lastTradeId"].toString(), "4099999");
    EXPECT_EQ(a["firstMs"].toInteger(), hour + 900);
    EXPECT_EQ(a["lastMs"].toInteger(), hour + 400);
    EXPECT_EQ(a["exchangeMs"].toInteger(), hour + 900);
    EXPECT_EQ(a["hourMs"].toInteger(), hour);
    EXPECT_EQ(a["endMs"].toInteger() - a["startMs"].toInteger(), unit);
    EXPECT_TRUE(a["closed"].toBool());
    for (const auto* absent : {"coverage", "observed", "expected", "conflicts"}) EXPECT_FALSE(a.contains(absent)) << absent;
    const auto rest = page(one["nextStartMs"].toInteger(), first + 3 * unit, 5)["bars"].toArray();
    ASSERT_EQ(rest.size(), 2);
    EXPECT_EQ(rest.at(0)["satoshis"].toInteger(), 240'000'000); // one whole fill, never split or rounded
    EXPECT_EQ(rest.at(0)["trades"].toInteger(), 1);
    EXPECT_EQ(rest.at(1)["state"].toString(), "forming");
    EXPECT_EQ(rest.at(1)["satoshis"].toInteger(), 99'999'999);
    EXPECT_FALSE(rest.at(1)["closed"].toBool(true));
    const auto empty = page(first - 9 * unit, first, 4);
    EXPECT_EQ(empty["axis"].toString(), "volumeGroups");
    EXPECT_EQ(empty["revision"].toString(), "32");
    EXPECT_TRUE(empty["bars"].toArray().isEmpty());
    EXPECT_TRUE(empty["nextStartMs"].isNull());
    // Another step, the tick series and the product are different series.
    EXPECT_FALSE(captureCandles(buffer, meta.symbol, first, first + 3 * unit, 10'000, 10, meta));
    EXPECT_FALSE(captureCandles(buffer, instrument::liveBtc, first, first + 3 * unit, unit, 10, meta));
    // A separator is counted and never becomes a bar.
    const std::vector<Map::Group> kept{groups[0]};
    Map::Hour broken = current;
    broken.state = HourState::Broken;
    broken.groups = 1;
    broken.verifiedThrough = 4'099'999;
    const Map::Delta withdrawn[] = {{broken, false, 0, 1, {}}};
    ASSERT_TRUE(buffer.updateVolume({11, 33, "live", 2, 1, false}, withdrawn, false));
    const auto after = page(first, first + 9 * unit, 9);
    EXPECT_EQ(after["revision"].toString(), "33");
    EXPECT_EQ(after["groups"].toInt(), 1);
    EXPECT_EQ(after["separators"].toInt(), 1);
    EXPECT_EQ(after["bars"].toArray().size(), 1);
    ViewportSnapshot view;
    view.meta = meta;
    view.meta.volume = VolumeSource{"live", 11, 33, 1, 1, 1, false};
    view.candleTimeframeMs = unit;
    const auto data = viewportJson(view)["data"].toObject();
    for (const auto* field : {"axis", "interval", "product", "satoshisPerGroup", "unitsPerSlot", "groups", "separators"})
        EXPECT_EQ(data[field], after[field]) << field;
    EXPECT_FALSE(data.contains("unitsPerExecution"));
    EXPECT_FALSE(data.contains("unitsPerTradeId"));
    // The local key reads the current chart only and can never be asked for upstream.
    const auto query = "symbol=TICK:VOLUME:BTC-USD&startMs=1&endMs=999999&timeframeMs=1000";
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", query}, meta.symbol).status, 200);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", query}, "BTC-USD").status, 409);
    EXPECT_EQ(validateQuery({"GET", "/api/v1/candles", query}, instrument::liveBtc).status, 409);
    EXPECT_EQ(validateControl({"POST", "/api/v1/symbol", {}, R"({"symbol":"TICK:VOLUME:BTC-USD"})"}, {}).status, 422);
}

TEST(AgentApiSnapshots, MaxLiveVolumePageFitsTheExistingResponseCeiling) {
    CandleSnapshot page;
    page.meta.symbol = instrument::liveBtcVolume;
    page.meta.volume = VolumeSource{"syncing", UINT64_MAX, UINT64_MAX, 32'768, 4'096, 250'000, true};
    page.timeframeMs = instrument::unitsPerVolumeSlot;
    for (int i = 0; i < 2000; ++i) {
        const qint64 end = (qint64(3) << 31) * page.timeframeMs - i * page.timeframeMs; // the last permitted slot
        CandleRow row{end - page.timeframeMs, end, 999999999999.1234, 9999999999999.123,
                      99999999999.123456, 999999999999.1234, 12345678901.123456, true, 0, 1'797'555'555'123};
        sentinel::marketdata::VolumeGroup g;
        g.hourMs = 1'797'555'600'000;
        g.fills = 250'000;
        g.firstId = 9'007'151'253'000 - 250'000;
        g.lastId = 9'007'151'253'999;
        g.firstMs = g.lastMs = 1'797'555'555'123;
        g.satoshis = INT64_MAX / 4;
        g.state = sentinel::marketdata::VolumeGroupState::Threshold;
        row.group = g;
        page.bars.push_back(row);
    }
    const auto bytes = jsonBytes(candlesJson(page));
    EXPECT_LT(bytes.size(), 1024 * 1024);
    EXPECT_EQ(QJsonDocument::fromJson(bytes).object()["data"].toObject()["bars"].toArray().size(), 2000);
}
