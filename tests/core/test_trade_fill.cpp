#include "flow/TradeFill.hpp"
#include <gtest/gtest.h>
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <algorithm>
#include <fstream>
#include <future>
#include <set>
#include <sstream>

int tradeFillBackfill(std::span<const std::string_view>, std::ostream&, std::ostream&);

namespace {
namespace fs = std::filesystem;
using namespace sentinel::flow::fill;
using sentinel::flow::Side;
using namespace std::chrono_literals;
using nlohmann::json;
constexpr int64_t ms = 1'790'866'531'878;
constexpr int64_t start = ms + 86'400'000;

Execution execution(uint64_t id) { return {id, ms, 44826.84, 0.12330261000000001, Side::Sell}; }
Gap gap(uint64_t a = 10, uint64_t b = 14, std::string product = "BTC-USD") {
    return {std::move(product), execution(a), execution(b)};
}

json trade(uint64_t id) {
    return {{"trade_id", id}, {"price", "44826.84000000"}, {"size", "0.12330261"},
            {"time", "2026-10-01T14:55:31.878999Z"}, {"side", "buy"}};
}

CoinbaseTradePage response(const json& rows) {
    return {200, rows.dump(), rows.empty() ? "0" : rows.back().at("trade_id").dump()};
}
CoinbaseTradePage page(const Request& request, const std::set<uint64_t>& missing = {}) {
    auto rows = json::array();
    for (unsigned i = 0; i < request.limit; ++i) {
        const auto id = request.after - 1 - i;
        if (!missing.contains(id)) rows.push_back(trade(id));
    }
    return response(rows);
}

std::string contents(const fs::path& file) {
    std::ifstream stream(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
void write(const fs::path& file, const std::string& bytes) {
    ASSERT_TRUE(std::ofstream(file, std::ios::binary) << bytes);
}
void rehash(const fs::path& dir, const std::string& stem) {
    const auto path = dir / (stem + ".manifest.json");
    auto manifest = json::parse(contents(path));
    const auto bytes = QByteArray::fromStdString(contents(dir / (stem + ".jsonl")));
    manifest["sha256"] = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().toStdString();
    write(path, manifest.dump() + "\n");
}

struct TradeFill : testing::Test {
    QTemporaryDir directory;
    fs::path root{directory.path().toStdString()};
    fs::path dir = root / "coinbase" / "BTC-USD";
    int64_t now = start;
    std::vector<Request> requests;
    std::vector<int64_t> starts;
    std::set<uint64_t> missing;
    std::function<CoinbaseTradePage(const Request&)> provider = [&](const Request& r) { return page(r, missing); };
    Fixture fixture{
        [&](const Request& req) {
            requests.push_back(req);
            starts.push_back(now);
            return provider(req);
        },
        [&] { return now; },
        [&](auto delay, auto) { now += delay.count(); }
    };
    void SetUp() override { ASSERT_TRUE(directory.isValid()); }
    Result run(const Gap& value = gap(), std::stop_token stop = {}) {
        return replay(root, std::span(&value, 1), fixture, stop).at(0);
    }
    Index index(std::span<const Pin> pins = {}) {
        return read(root, "BTC-USD", pins, Source::Fixture);
    }
};

TEST_F(TradeFill, ExactFeedFieldsEndpointExclusionAndMakerFlipOnce) {
    provider = [](const Request& r) {
        auto rows = json::parse(page(r).body);
        rows[1]["side"] = "sell";
        rows[1]["time"] = "2026-10-01T14:55:31.878999999Z";
        rows[2]["time"] = "2026-10-01T14:55:31.878Z";
        rows[2]["product_id"] = r.product;
        return response(rows);
    };
    const auto result = run();
    ASSERT_EQ(result.filled, 3u) << result.error;
    ASSERT_EQ(requests, (std::vector<Request>{{"BTC-USD", 15, 5}}));
    const auto catalog = index();
    EXPECT_FALSE(catalog.ids.at(10).backfilled);
    EXPECT_FALSE(catalog.ids.at(14).backfilled);
    EXPECT_EQ(catalog.ids.at(12).values.front(), execution(12));
    EXPECT_EQ(catalog.ids.at(13).values.front().ms, ms);
    EXPECT_EQ(catalog.ids.at(13).values.front().aggressor, Side::Buy);
    EXPECT_EQ(catalog.ids.at(11).values.front().aggressor, Side::Sell);
    EXPECT_TRUE(read(root, "BTC-USD").ids.empty());
    EXPECT_EQ(catalog.dependencies(11, 12), catalog.pins);
    EXPECT_TRUE(catalog.dependencies(15, 17).empty());
}

TEST_F(TradeFill, OctoberFirstNamedOmissionsRecoverOnlyTheSixteenIds) {
    const std::vector<Gap> gaps{
        gap(1100950970, 1100950975), gap(1101035039, 1101035050),
        gap(846432841, 846432843, "ETH-USD"), gap(175259061, 175259063, "DOGE-USD")};
    const auto result = replay(root, gaps, fixture);
    ASSERT_EQ(result.size(), gaps.size());
    size_t count = 0;
    for (const auto& g : gaps) {
        const auto catalog = read(root, g.product, {}, Source::Fixture);
        for (uint64_t id = g.a.id + 1; id < g.b.id; ++id) {
            ASSERT_TRUE(catalog.ids.at(id).backfilled);
            EXPECT_EQ(catalog.ids.at(id).values, std::vector<Execution>{execution(id)});
            ++count;
        }
        EXPECT_FALSE(catalog.ids.at(g.a.id).backfilled);
        EXPECT_FALSE(catalog.ids.at(g.b.id).backfilled);
    }
    EXPECT_EQ(count, 16u);
    EXPECT_EQ(requests.size(), 4u);
}

TEST_F(TradeFill, DecemberFifteenthPowerCutHas13809IdsAcrossFourteenChainedPages) {
    const auto outage = gap(1187621886, 1187635696);
    const auto result = run(outage);
    ASSERT_EQ(result.filled, 13809u) << result.error;
    EXPECT_EQ(result.open, 0u);
    ASSERT_EQ(requests.size(), 14u);
    for (size_t i = 0; i < requests.size(); ++i) {
        EXPECT_EQ(requests[i].after, outage.b.id + 1 - i * 1000);
        EXPECT_EQ(requests[i].limit, i == 13 ? 811u : 1000u);
        if (i) EXPECT_GE(starts[i] - starts[i - 1], 500);
    }
    const auto catalog = index();
    EXPECT_EQ(catalog.ids.size(), 13811u);
    EXPECT_EQ(catalog.ids.at(1187621887).values.front(), execution(1187621887));
    EXPECT_EQ(catalog.ids.at(1187635695).values.front(), execution(1187635695));
}

TEST_F(TradeFill, MissingNeighbourAndThrottleRetryThenRemainOpen) {
    for (const auto& reply : {response({trade(13), trade(12), trade(11), trade(10)}),
                              response({trade(14), trade(13), trade(12), trade(11), trade(9)}),
                              CoinbaseTradePage{200, "[]"}, CoinbaseTradePage{429},
                              CoinbaseTradePage{503}, CoinbaseTradePage{0}}) {
        starts.clear();
        provider = [&](const Request&) { return reply; };
        const auto t = now;
        const auto result = run();
        EXPECT_EQ(result.open, 3u);
        EXPECT_EQ(result.gone, 0u);
        EXPECT_EQ(starts, (std::vector<int64_t>{t, t + 30000, t + 150000, t + 750000}));
        EXPECT_TRUE(index().pins.empty());
    }
}

TEST_F(TradeFill, OlderRowsBelowLowerBoundAreValidatedButNeverAdmitted) {
    provider = [](const Request& r) {
        return r.after == 15 ? response({trade(14), trade(13), trade(11), trade(10), trade(8)})
                             : response({trade(13), trade(11), trade(10)});
    };
    ASSERT_EQ(run().gone, 1u);
    const auto catalog = index();
    EXPECT_TRUE(catalog.gone(12));
    EXPECT_FALSE(catalog.gone(9));
    EXPECT_FALSE(catalog.ids.contains(8));
}

TEST_F(TradeFill, InvalidFieldsCannotSupplyAnyId) {
    auto valid = json::parse(page({"BTC-USD", 15, 5}).body);
    const std::vector<std::pair<std::string, json>> bad{
        {"price", "1e3"}, {"price", " 1"}, {"price", 1.0}, {"price", "1."}, {"price", "0"},
        {"size", ".5"}, {"size", "+0.1"}, {"size", "1.0.0"}, {"size", "NaN"}, {"size", "-1"},
        {"side", "BUY"}, {"side", "other"}, {"product_id", "ETH-USD"}, {"product", "ETH-USD"},
        {"time", "2026-02-29T14:55:31.878Z"}, {"time", "2026-10-01T14:55:31.8+00:00"},
        {"time", "2026-10-01T14:55:31.Z"}, {"time", "2026-10-01T14:55:31.0000000000Z"},
        {"time", "2026-10-01T14:55:32.879Z"}, {"time", "2026-10-01T24:55:31Z"},
        {"trade_id", -1}, {"trade_id", 13.0}, {"trade_id", "18446744073709551616"},
        {"trade_id", 14}, {"trade_id", 12}};
    for (const auto& [key, value] : bad) {
        auto rows = valid;
        rows[1][key] = value;
        provider = [&](const Request&) { return response(rows); };
        EXPECT_EQ(run().open, 3u) << key << "=" << value.dump();
    }
    EXPECT_TRUE(index().pins.empty());
}

TEST_F(TradeFill, AmbiguousOrUnparseablePageNeverPublishes) {
    const auto clean = page({"BTC-USD", 15, 5});
    auto duplicate = clean;
    duplicate.body.insert(2, R"("side":"sell",)");
    for (auto reply : {duplicate, CoinbaseTradePage{200, "not json", "10"},
                       CoinbaseTradePage{200, clean.body, "10", "truncated"},
                       CoinbaseTradePage{400, clean.body, "10"}}) {
        provider = [&](const Request&) { return reply; };
        EXPECT_EQ(run().open, 3u);
    }
    EXPECT_TRUE(index().pins.empty());
}

TEST_F(TradeFill, WrongNeighbourFailsAtOneMillisecondOrOneUlp) {
    for (auto which : {0u, 4u}) {
        for (auto field : {"time", "size", "price", "side"}) {
            auto rows = json::parse(page({"BTC-USD", 15, 5}).body);
            rows[which].update({{field, json{{"time", "2026-10-01T14:55:31.877999Z"},
                                           {"size", "0.12330261000000002"}, {"price", "44826.84000000001"},
                                           {"side", "sell"}}.at(field)}});
            provider = [&](const Request&) { return response(rows); };
            EXPECT_EQ(run().open, 3u) << field;
        }
    }
    EXPECT_TRUE(index().pins.empty());
}

TEST_F(TradeFill, InvalidCursorOrRepeatedBoundaryIsNotAnAbsence) {
    for (auto cursor : {"", "011", "1000", "9", "11", "-1", "18446744073709551616"}) {
        provider = [&](const Request& r) {
            auto p = page(r);
            p.cbAfter = cursor;
            return p;
        };
        EXPECT_EQ(run().open, 3u) << cursor;
    }
    provider = [](const Request& r) {
        return r.after == 15 ? response({trade(14), trade(13)}) : response({trade(13), trade(12), trade(10)});
    };
    EXPECT_EQ(run().open, 3u);
    EXPECT_TRUE(index().firstObservations.empty());
    EXPECT_TRUE(index().pins.empty());
}

TEST_F(TradeFill, SkippedIdAtPageEdgeNeedsTwoBracketedObservations) {
    missing = {101};
    const auto result = run(gap(100, 1101));
    ASSERT_EQ(result.gone, 1u) << result.error;
    EXPECT_EQ(result.filled, 999u);
    EXPECT_EQ(requests, (std::vector<Request>{{"BTC-USD", 1102, 1000}, {"BTC-USD", 102, 2}, {"BTC-USD", 103, 3}}));
    ASSERT_EQ(starts.size(), 3u);
    EXPECT_EQ(starts[2] - starts[1], 600000);
    const auto catalog = index();
    EXPECT_TRUE(catalog.gone(101));
    EXPECT_FALSE(catalog.gone(102));
    ASSERT_EQ(catalog.pins.size(), 2u);
    EXPECT_EQ(run(gap(100, 1101)).requests, 0u);
}

TEST_F(TradeFill, RestartKeepsFirstObservationAndCannotPromoteEarlyRetry) {
    missing = {12};
    std::stop_source stop;
    fixture.wait = [&](auto delay, auto) {
        EXPECT_EQ(delay, 10min);
        stop.request_stop();
    };
    const auto first = run(gap(), stop.get_token());
    EXPECT_EQ(first.filled, 2u);
    EXPECT_EQ(first.open, 1u);
    ASSERT_EQ(index().firstObservations.size(), 1u);
    EXPECT_FALSE(index().gone(12));
    now += 599999;
    fixture.wait = [&](auto delay, auto) { now += delay.count(); };
    fixture.observedMs = [&] { return start + 599999; };
    EXPECT_EQ(run().open, 1u);
    ASSERT_EQ(starts.size(), 2u);
    EXPECT_EQ(starts.back(), start + 600000);
    EXPECT_FALSE(index().gone(12));
    fixture.observedMs = {};
    EXPECT_EQ(run().gone, 1u);
    EXPECT_TRUE(index().gone(12));
    EXPECT_EQ(requests.back(), (Request{"BTC-USD", 14, 3}));
    const auto pinned = index().pins;
    write(dir / "10-14.r1.jsonl", "damaged\n");
    EXPECT_FALSE(index().gone(12));
    EXPECT_THROW(index(pinned), std::exception);
}

TEST_F(TradeFill, ErrorAfterFirstObservationLeavesGapOpenUntilLaterValidReply) {
    missing = {12};
    provider = [&](const Request& r) { return requests.size() == 1 ? page(r, missing) : CoinbaseTradePage{429}; };
    const auto first = run();
    EXPECT_EQ(first.requests, 5u);
    EXPECT_EQ(first.open, 1u);
    EXPECT_EQ(first.gone, 0u);
    EXPECT_EQ(index().firstObservations.size(), 1u);
    provider = [](const Request& r) { return page(r); };
    EXPECT_EQ(run().filled, 3u);
    EXPECT_FALSE(index().gone(12));
    EXPECT_TRUE(index().ids.at(12).backfilled);
}

TEST_F(TradeFill, TwoSeparateAbsencesCanResolveDifferently) {
    provider = [](const Request& r) {
        return r.after == 18 ? page(r, {11, 14, 15}) : page(r, {11, 15});
    };
    const auto result = run(gap(10, 17));
    EXPECT_EQ(requests, (std::vector<Request>{{"BTC-USD", 18, 8}, {"BTC-USD", 13, 3}, {"BTC-USD", 17, 4}}));
    EXPECT_EQ(result.filled, 4u);
    EXPECT_EQ(result.gone, 2u);
    const auto catalog = index();
    EXPECT_TRUE(catalog.gone(11));
    EXPECT_TRUE(catalog.gone(15));
    EXPECT_TRUE(catalog.ids.at(14).backfilled);
    EXPECT_EQ(run(gap(10, 17)).requests, 0u);
}

TEST_F(TradeFill, ManifestDigestAndSealPinAreIndependentlyRequired) {
    ASSERT_EQ(run().filled, 3u);
    auto pins = index().pins;
    ASSERT_EQ(pins.size(), 1u);
    pins.front().manifestSha256.assign(64, '0');
    EXPECT_THROW(index(pins), std::exception);
    const auto path = dir / "10-14.r1.manifest.json";
    auto row = json::parse(contents(path));
    row["sha256"] = std::string(64, '0');
    write(path, row.dump() + "\n");
    EXPECT_TRUE(index().pins.empty());
}

TEST_F(TradeFill, NumericRevisionSelectionAndRequiredPinsFailClosed) {
    // With no interior prints, the retry has exactly the same (a,b) key.
    missing = {11, 12, 13};
    fs::create_directories(dir);
    write(dir / "10-14.r8.jsonl", "uncommitted body\n");
    ASSERT_EQ(run().gone, 3u);
    EXPECT_EQ(contents(dir / "10-14.r8.jsonl"), "uncommitted body\n");
    const auto latest = index();
    ASSERT_EQ(latest.pins.size(), 1u);
    EXPECT_EQ(latest.pins.front().revision, 10u);
    EXPECT_TRUE(latest.gone(12));
    auto forged = latest.pins;
    forged[0].manifestSha256 = std::string(64, '0');
    EXPECT_THROW(index(forged), std::exception);
    const auto body = dir / "10-14.r10.jsonl";
    write(body, contents(body) + " \n");
    EXPECT_THROW(index(latest.pins), std::exception);
    const auto older = index();
    ASSERT_EQ(older.pins.size(), 1u);
    EXPECT_EQ(older.pins.front().revision, 9u);
    EXPECT_FALSE(older.gone(12));
    EXPECT_EQ(older.firstObservations.size(), 1u);
    fs::remove(body);
    EXPECT_THROW(index(latest.pins), std::exception);
}

TEST_F(TradeFill, RehashedBrokenChainAndAlteredFillsAreRejected) {
    provider = [](const Request& r) {
        return r.after == 15 ? response({trade(14), trade(13)}) : page(r);
    };
    ASSERT_EQ(run().filled, 3u);
    const auto path = dir / "10-14.r1.jsonl";
    const auto valid = contents(path);
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
             {R"("after":"13")", R"("after":"12")"}, {R"("product":"BTC-USD")", R"("product":"ETH-USD")"},
             {R"("aggressor":"sell","id":"12")", R"("aggressor":"buy","id":"12")"}}) {
        auto corrupt = valid;
        const auto offset = corrupt.find(from);
        ASSERT_NE(offset, std::string::npos);
        corrupt.replace(offset, from.size(), to);
        write(path, corrupt);
        rehash(dir, "10-14.r1");
        EXPECT_TRUE(index().ids.empty());
    }
}

TEST_F(TradeFill, RepeatedAndOverlappingGapsOnlyRequestUncoveredSubranges) {
    missing = {14};
    ASSERT_EQ(run(gap(12, 16)).gone, 1u);
    requests.clear();
    const auto wider = gap(10, 18);
    const std::vector<Gap> input{wider, wider, gap(12, 16)};
    const auto results = replay(root, input, fixture);
    EXPECT_EQ(requests, (std::vector<Request>{{"BTC-USD", 14, 4}, {"BTC-USD", 19, 4}}));
    EXPECT_EQ(results[0].filled, 6u);
    EXPECT_EQ(results[0].gone, 1u);
    EXPECT_EQ(results[1].requests, 0u);
    EXPECT_EQ(results[2].requests, 0u);
    const auto first = index().pins;
    EXPECT_EQ(run(wider).requests, 0u);
    EXPECT_EQ(index().pins, first);
}

TEST_F(TradeFill, RecheckQueuedOverlapsAfterTheFirstFetchPublishes) {
    const std::vector<Gap> input{gap(10, 14), gap(12, 18)};
    const auto results = replay(root, input, fixture);
    EXPECT_EQ(requests, (std::vector<Request>{{"BTC-USD", 15, 5}, {"BTC-USD", 19, 6}}));
    EXPECT_EQ(results[0].filled, 3u);
    EXPECT_EQ(results[1].filled, 5u);
}

TEST_F(TradeFill, GoneCannotSupplyAnUnobservedBound) {
    missing = {11, 12};
    ASSERT_EQ(run(gap(10, 13)).gone, 2u);
    const auto wider = run(gap(9, 14));
    EXPECT_EQ(wider.requests, 0u);
    EXPECT_EQ(wider.open, 2u);
    EXPECT_EQ(wider.gone, 2u);
    EXPECT_FALSE(index().gone(10));
    EXPECT_FALSE(index().gone(13));
    EXPECT_EQ(run(gap(9, 14)).requests, 0u);
}

TEST_F(TradeFill, LaterEndpointContradictsGoneButCannotBeUsedAsAFill) {
    missing = {12};
    ASSERT_EQ(run(gap(10, 13)).gone, 1u);
    missing.clear();
    ASSERT_EQ(run(gap(12, 16)).filled, 3u);
    const auto catalog = index();
    ASSERT_TRUE(catalog.ids.contains(12));
    EXPECT_FALSE(catalog.gone(12));
    EXPECT_FALSE(catalog.ids.at(12).backfilled);
    const auto result = run(gap(10, 16));
    EXPECT_EQ(result.requests, 0u);
    EXPECT_EQ(result.open, 1u);
    EXPECT_EQ(result.filled, 4u);
    EXPECT_EQ(result.gone, 0u);
}

TEST_F(TradeFill, BadLiveGapDoesNotDiscardGoodJobsAndErrorsAreSafe) {
    auto inverted = gap(22, 24);
    inverted.a.ms += 1001;
    const std::vector<Gap> input{gap(13, 9), inverted, gap()};
    const auto results = replay(root, input, fixture);
    ASSERT_EQ(results.size(), 3u);
    EXPECT_FALSE(results[0].error.empty());
    EXPECT_FALSE(results[1].error.empty());
    EXPECT_EQ(results[2].filled, 3u);
    EXPECT_EQ(requests.size(), 1u);
    provider = [](const Request&) { return CoinbaseTradePage{403, "sensitive", "", "sensitive"}; };
    EXPECT_EQ(run(gap(40, 43)).error, "HTTP 403");
    provider = [](const Request&) { return CoinbaseTradePage{0, {}, {}, "TLS handshake: sensitive"}; };
    EXPECT_EQ(run(gap(50, 53)).error, "TLS handshake failed");
    provider = [](const Request&) { return CoinbaseTradePage{200, "[sensitive", "60"}; };
    EXPECT_EQ(run(gap(60, 63)).error, "invalid trade page JSON");
}

TEST_F(TradeFill, BackgroundServiceAdmitsNewWorkDuringRetryAndJoinsOnStop) {
    std::promise<void> retrying, committed;
    auto retry = retrying.get_future(), published = committed.get_future();
    provider = [&](const Request& r) {
        if (r.after == 15) {
            retrying.set_value();
            return CoinbaseTradePage{429};
        }
        return page(r);
    };
    Service service(root, fixture, [&](const std::string&) { committed.set_value(); }, {});
    const auto first = gap();
    service.submit(std::span(&first, 1));
    ASSERT_EQ(retry.wait_for(3s), std::future_status::ready);
    auto inverted = gap(100, 104);
    inverted.a.ms = inverted.b.ms + 1001;
    const std::array later{inverted, gap(100, 104), first, gap(100, 104)};
    service.submit(later);
    ASSERT_EQ(published.wait_for(3s), std::future_status::ready);
    service.stop();
    service.submit(later); // shutdown is final
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_EQ(requests.back().after, 105u);
    EXPECT_GE(starts[1] - starts[0], 500);
    EXPECT_EQ(index().pins.size(), 1u);
    EXPECT_TRUE(read(root, "BTC-USD").pins.empty()); // no live-source crossing
}

TEST_F(TradeFill, NewerFirstRetriesYieldToReadyGapsAndRateLimitAllProducts) {
    auto newer = gap(10, 14, "ETH-USD");
    newer.b.ms += 1;
    const std::vector<Gap> input{gap(), newer};
    provider = [&](const Request& r) {
        if (requests.size() == 1) return CoinbaseTradePage{500};
        auto rows = json::parse(page(r).body);
        if (r.product == "ETH-USD") rows[0]["time"] = "2026-10-01T14:55:31.879Z";
        return response(rows);
    };
    const auto results = replay(root, input, fixture);
    ASSERT_EQ(results.size(), 2u);
    EXPECT_EQ(results.front().gap.product, "ETH-USD");
    EXPECT_EQ(results.front().filled, 3u);
    EXPECT_EQ(results.front().requests, 2u);
    EXPECT_EQ(results.back().filled, 3u);
    EXPECT_EQ(starts, (std::vector<int64_t>{start, start + 500, start + 30000}));
    EXPECT_EQ(requests[1].product, "BTC-USD");
}

TEST_F(TradeFill, CatalogWideConflictPreservesBothPayloadsAndTradeBeatsGone) {
    missing = {12};
    ASSERT_EQ(run().gone, 1u);
    const auto destination = dir;
    const auto original = root;
    for (bool conflict : {false, true}) {
        root = original / (conflict ? "other" : "same");
        provider = [&](const Request& req) {
            auto rows = json::parse(page(req).body);
            if (conflict) for (auto& item : rows)
                if (item["trade_id"] == 12) item["price"] = "44826.85";
            return response(rows);
        };
        ASSERT_EQ(run(conflict ? gap(9, 13) : gap(11, 15)).filled, 3u);
        for (const auto& item : fs::directory_iterator(root / "coinbase/BTC-USD"))
            fs::copy_file(item.path(), destination / item.path().filename());
        if (!conflict) {
            const auto merged = read(original, "BTC-USD", {}, Source::Fixture);
            EXPECT_TRUE(merged.ids.at(12).backfilled);
            EXPECT_FALSE(merged.ids.at(12).conflict());
            EXPECT_FALSE(merged.gone(12));
        }
    }
    root = original;
    const auto catalog = index();
    EXPECT_FALSE(catalog.gone(12));
    EXPECT_TRUE(catalog.ids.at(12).conflict());
    EXPECT_EQ(catalog.ids.at(12).values.size(), 2u);
    EXPECT_FALSE(catalog.ids.at(11).conflict());
    const auto result = run();
    EXPECT_EQ(result.requests, 0u);
    EXPECT_EQ(result.open, 1u);
    EXPECT_EQ(result.filled, 2u);
    EXPECT_EQ(result.gone, 0u);
}

TEST_F(TradeFill, ConcurrentReadersSeeOnlyCommittedInputAndOneWriterWins) {
    provider = [&](const Request& req) {
        auto reader = std::async(std::launch::async, [&] {
            EXPECT_TRUE(index().pins.empty());
            Fixture other = fixture;
            other.fetch = [](const Request& r) { return page(r); };
            const auto otherGap = gap(20, 25);
            EXPECT_THROW(replay(root, std::span(&otherGap, 1), other), std::runtime_error);
        });
        reader.get();
        return page(req);
    };
    ASSERT_EQ(run().filled, 3u);
    EXPECT_EQ(index().pins.size(), 1u);
}

TEST_F(TradeFill, InterruptMidChainLeavesNoPrefixAndCanRestart) {
    std::stop_source stop;
    provider = [&](const Request& r) {
        if (requests.size() == 2) stop.request_stop();
        return page(r);
    };
    const auto large = gap(1, 2010);
    EXPECT_EQ(run(large, stop.get_token()).open, 2008u);
    EXPECT_TRUE(index().pins.empty());
    EXPECT_EQ(run(large).filled, 2008u);
    EXPECT_EQ(index().pins.size(), 1u);
}

TEST_F(TradeFill, CheckedUnsignedArithmeticAndSparseAbsenceDoNotExpandRange) {
    EXPECT_THROW(run(gap(0, UINT64_MAX)), std::runtime_error);
    EXPECT_THROW(run(gap(10, 9)), std::runtime_error);
    EXPECT_THROW(run(gap(10, 11)), std::runtime_error);
    EXPECT_THROW(run(gap(10, 14, "../BTC-USD")), std::runtime_error);
    EXPECT_TRUE(requests.empty());
    const auto huge = gap(0, UINT64_MAX - 1);
    provider = [&](const Request& r) {
        EXPECT_EQ(r.after, UINT64_MAX);
        EXPECT_EQ(r.limit, 1000u);
        return response({trade(huge.b.id), trade(0)});
    };
    const auto result = run(huge);
    ASSERT_EQ(result.gone, UINT64_MAX - 2) << result.error;
    EXPECT_EQ(result.requests, 2u);
    EXPECT_EQ(index().goneRanges.size(), 1u);
    EXPECT_EQ(run(huge).requests, 0u);
}

TEST_F(TradeFill, ToolRequiresExplicitModeAndSelectsOnlyMatchingArchivedAuditGaps) {
    const auto audit = (root / "audit.json").string();
    const auto pages = (root / "pages.jsonl").string();
    const auto output = (root / "out").string();
    const auto value = [](uint64_t id) {
        return json{{"id", std::to_string(id)}, {"ms", ms}, {"price", 44826.84},
                    {"size", 0.12330261000000001}, {"aggressor", "sell"}};
    };
    const auto auditGap = [&](uint64_t a) {
        return json{{"a", value(a)}, {"b", value(a + 4)},
                    {"first_id", std::to_string(a + 1)}, {"last_id", std::to_string(a + 3)}};
    };
    json input;
    input["products"]["BTC-USD"]["gap_list"] = {auditGap(10), auditGap(20)};
    write(audit, input.dump());
    const std::vector<std::string_view> args{"--audit", audit, "--output", output, "--fixtures", pages};
    std::ostringstream report, error;
    EXPECT_EQ(tradeFillBackfill(std::span(args).first(4), report, error), 1);
    EXPECT_FALSE(fs::exists(output));
    const auto reply = page({"BTC-USD", 15, 5});
    json row{{"product", "BTC-USD"}, {"gap", {"11", "13"}}, {"status", 200}, {"body", reply.body},
             {"cb_after", reply.cbAfter}, {"url", "https://api.exchange.coinbase.com/products/ETH-USD/trades?after=15&limit=5"}};
    write(pages, row.dump() + "\n");
    EXPECT_EQ(tradeFillBackfill(args, report, error), 2);
    EXPECT_EQ(json::parse(report.str())["open"], 3);
    report.str("");
    row["url"] = "https://api.exchange.coinbase.com/products/BTC-USD/trades?after=15&limit=5";
    write(pages, row.dump() + "\n");
    EXPECT_EQ(tradeFillBackfill(args, report, error), 0) << error.str();
    const auto summary = json::parse(report.str());
    EXPECT_EQ(summary["gaps"].size(), 1u);
    EXPECT_EQ(summary["filled"], 3);
    EXPECT_EQ(summary["open"], 0);
    EXPECT_EQ(summary["pages"], 1);
}
} // namespace
