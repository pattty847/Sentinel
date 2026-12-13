// Accepted-fill fixtures only: no server, journal mutation, sockets or GUI.
// Adversarial byte fixtures repair CRCs to exercise semantic decode boundaries.
#include "flow/ExecutionEventBuilder.hpp"
#include "flow/ExecutionEventCodec.hpp"
#include "flow/FlowBarBuilder.hpp"
#include "flow/FlowDayFile.hpp"
#include "flow/FlowChunkPrimitives.hpp"
#include "protocol/ChunkFrame.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <bit>
#include <numeric>
#include <random>
#include <zstd.h>

namespace ev = sentinel::flow::events;
namespace flc = sentinel::flow::chunks;
using sentinel::flow::Side;
using sentinel::flow::FlowBarBuilder;
namespace {
constexpr int64_t T0 = 1'763'596'800'000;
ev::Coverage coverage(flc::Status status = flc::Status::Complete) {
    ev::Coverage out; out.fill(status); return out;
}
ev::ExecutionEvent fill(std::string id, int64_t offset = 1, int64_t ns = 123,
                        Side side = Side::Buy, double price = 100, double size = 0.01) {
    return {std::move(id), T0 + offset, (T0 + offset) * 1'000'000 + ns, price, size, side};
}
void put(std::vector<uint8_t>& bytes, size_t at, uint64_t value, size_t count) {
    for (size_t i = 0; i < count; ++i) bytes.at(at + i) = uint8_t(value >> (i * 8));
}
uint64_t get(std::span<const uint8_t> bytes, size_t at, size_t count) {
    flc::detail::In in{bytes.subspan(at, count)}; return in.fixed(count);
}
void repairPart(std::vector<uint8_t>& part) { put(part, part.size() - 4, flc::crc32(std::span(part).first(part.size() - 4)), 4); }
std::vector<uint8_t> rawOf(const std::vector<uint8_t>& part) {
    std::vector<uint8_t> raw(size_t(get(part, 96, 4)));
    EXPECT_EQ(ZSTD_decompress(raw.data(), raw.size(), part.data() + ev::PartHeaderBytes,
                             part.size() - ev::PartHeaderBytes - 4), raw.size());
    return raw;
}
std::vector<uint8_t> replaceRaw(const std::vector<uint8_t>& part, const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> packed(ZSTD_compressBound(raw.size()));
    packed.resize(ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), 3));
    std::vector<uint8_t> out(part.begin(), part.begin() + ev::PartHeaderBytes);
    put(out, 96, raw.size(), 4); put(out, 100, packed.size(), 4); put(out, 104, flc::crc32(raw), 4);
    out.insert(out.end(), packed.begin(), packed.end()); out.resize(out.size() + 4); repairPart(out);
    return out;
}
std::vector<uint8_t> sectionOf(const std::vector<std::vector<uint8_t>>& parts, uint64_t total) {
    flc::detail::Out out;
    for (char c : {'E', 'E', 'H', '1'}) out.fixed(uint8_t(c), 1);
    out.fixed(1, 2); out.fixed(0, 2); out.fixed(T0, 8); out.fixed(total, 8); out.fixed(parts.size(), 4);
    for (const auto& part : parts) { out.fixed(part.size(), 4); out.b.insert(out.b.end(), part.begin(), part.end()); }
    return out.b;
}
flc::DayFile dayWith(const ev::Hour& hour, size_t entry = 26) {
    flc::DayFile day;
    day.instrument = "coinbase:BTC-USD"; day.dayStartMs = T0; day.grid = {100, 100, 100'000'000, 100'000'000};
    day.sections[entry] = {true, 0, 0x123456789ABCDEF0, ev::encodeHour(hour)};
    return day;
}
void repairDay(std::vector<uint8_t>& bytes, size_t entry) {
    const auto header = size_t(get(bytes, 6, 2)), tableEntry = header + entry * flc::TableEntryBytes;
    const auto offset = size_t(get(bytes, tableEntry, 4)), length = size_t(get(bytes, tableEntry + 8, 4));
    put(bytes, tableEntry + 12, flc::crc32(std::span(bytes).subspan(offset, length)), 4);
    put(bytes, header - 4, flc::crc32(std::span(bytes).subspan(header, flc::DaySections * flc::TableEntryBytes)), 4);
    put(bytes, 8, 0, 4); put(bytes, 8, flc::crc32(std::span(bytes).first(header)), 4);
}
}

TEST(ExecutionEvent, RandomizedLosslessTapesPreserveNanosecondsAndDoubleBits) {
    std::mt19937_64 random(232);
    for (size_t trial = 0; trial < 40; ++trial) {
        ev::Hour hour{T0, coverage(), {}};
        for (size_t i = 0; i < 100 + trial * 37; ++i) {
            const int64_t ms = int64_t(random() % 400) * 100; // equal ms, equal ns and sweeps
            const int64_t ns = int64_t(random() % 3);
            std::string id = std::to_string(i);
            if (i % 7 == 0) id = "00" + id;
            if (i % 11 == 0) id = "opaque/" + id;
            if (i % 17 == 0) id = ""; // anonymous fills must survive, including equal keys
            const auto price = std::bit_cast<double>((uint64_t(1030) << 52) | (random() & ((1ull << 52) - 1)));
            const auto size = std::bit_cast<double>((uint64_t(1000) << 52) | (random() & ((1ull << 52) - 1)));
            hour.events.push_back(fill(id, ms, ns, Side(random() % 3), price, size));
        }
        std::stable_sort(hour.events.begin(), hour.events.end(), ev::less);
        const auto bytes = ev::encodeHour(hour);
        const auto decoded = ev::decodeHour(bytes, T0);
        ASSERT_EQ(decoded, hour) << trial;
        EXPECT_EQ(ev::encodeHour(decoded), bytes);
        for (size_t i = 0; i < hour.events.size(); ++i) {
            EXPECT_EQ(std::bit_cast<uint64_t>(decoded.events[i].price), std::bit_cast<uint64_t>(hour.events[i].price));
            EXPECT_EQ(std::bit_cast<uint64_t>(decoded.events[i].size), std::bit_cast<uint64_t>(hour.events[i].size));
        }
    }
}

TEST(ExecutionEvent, OrderingMatchesFlowBuilderIncludingNumericTiesAndOverflowIds) {
    const std::vector<std::string> ids{"", "z", "2", "10", "02", "001", "1", "-1", "+1", "a",
                                      "18446744073709551615", "18446744073709551616"};
    for (size_t i = 0; i < ids.size(); ++i) for (size_t j = 0; j < ids.size(); ++j) {
        if (i == j) continue;
        auto a = fill(ids[i], 1, 999, Side::Buy, 100 + double(i));
        auto b = fill(ids[j], 1, 1, Side::Sell, 100 + double(j));
        FlowBarBuilder flow(ev::MinuteMs, 1, 100, 100'000'000, 100'000'000);
        ASSERT_EQ(flow.add({a.id, a.exchangeMs, a.price, a.size, a.side}), FlowBarBuilder::AddResult::Accepted);
        ASSERT_EQ(flow.add({b.id, b.exchangeMs, b.price, b.size, b.side}), FlowBarBuilder::AddResult::Accepted);
        const auto bar = flow.bars().front();
        EXPECT_EQ(bar.open, ev::less(a, b) ? a.price : b.price) << a.id << "/" << b.id;
        EXPECT_EQ(bar.close, ev::less(a, b) ? b.price : a.price);
    }
    EXPECT_TRUE(ev::less(fill("z", 0), fill("1", 1)));
    ev::Hour hour{T0, coverage(), {fill("10", 1, 0), fill("2", 1, 999)}};
    EXPECT_ANY_THROW(ev::encodeHour(hour));
}

TEST(ExecutionEvent, SweepsAndTinyFillsRemainIndividualWithNoTopNOrStorageFloor) {
    ev::Hour hour{T0, coverage(), {}};
    for (int i = 0; i < 100; ++i)
        hour.events.push_back(fill(std::to_string(i), 10, i / 10, i < 50 ? Side::Buy : Side::Sell,
                                   100 + double(i), i % 2 ? 0.38 : 1e-12));
    const auto decoded = ev::decodeHour(ev::encodeHour(hour), T0);
    EXPECT_EQ(decoded, hour);
    EXPECT_EQ(decoded.events.size(), 100u);
}

TEST(ExecutionEvent, BuilderEnforcesSealDeadlineReceiveOrderAndWholeHourIdentity) {
    const auto hour = ev::buildHour(T0, coverage(), [](ev::Builder& builder) {
        builder.receive(T0 + ev::MinuteMs + 300'000 - 1);
        EXPECT_TRUE(builder.accepted(fill("1", 0)));
        EXPECT_TRUE(builder.accepted(fill("", 1)));
        EXPECT_TRUE(builder.accepted(fill("", 1))); // no invented anonymous dedup
        EXPECT_FALSE(builder.accepted(fill("1", 2))); // first accepted identity owns it
        builder.receive(T0 + ev::MinuteMs + 300'000);
        EXPECT_FALSE(builder.accepted(fill("2", 59'999))); // equality seals the minute
        builder.receive(T0 + 100); // receive regression cannot reopen it
        EXPECT_FALSE(builder.accepted(fill("3", 1)));
        EXPECT_TRUE(builder.accepted(fill("4", ev::MinuteMs)));
        EXPECT_FALSE(builder.accepted(fill("before", -1, 999'999)));
        EXPECT_FALSE(builder.accepted(fill("after", ev::HourMs)));
        builder.receive(T0 + ev::HourMs + 300'000);
        EXPECT_FALSE(builder.accepted(fill("last", ev::HourMs - 1)));
    });
    ASSERT_EQ(hour.events.size(), 4u);
    EXPECT_EQ(hour.events.front().id, "1"); EXPECT_EQ(hour.events.back().id, "4");
}

TEST(ExecutionEvent, ScanOrderRestartAndReconnectDuplicatesHaveIdenticalBytes) {
    std::vector<ev::ExecutionEvent> tape;
    for (int i = 0; i < 5000; ++i) tape.push_back(fill(std::to_string(i), i % 100, i % 10));
    const auto run = [&](const auto& input, bool reconnect) {
        return ev::encodeHour(ev::buildHour(T0, coverage(), [&](ev::Builder& builder) {
            builder.receive(T0 + 1000);
            for (const auto& e : input) EXPECT_TRUE(builder.accepted(e));
            if (reconnect) for (const auto& e : input) EXPECT_FALSE(builder.accepted(e));
            builder.receive(T0 + ev::HourMs + 300'000);
        }));
    };
    const auto expected = run(tape, false);
    EXPECT_EQ(run(tape, true), expected); // repeats beyond FlowBarBuilder's 4096 live-ID window
    std::shuffle(tape.begin(), tape.end(), std::mt19937(232));
    EXPECT_EQ(run(tape, true), expected);
}

TEST(ExecutionEvent, MissingDamagedAndUnsealedScansCannotBecomeEmptyCoverage) {
    EXPECT_ANY_THROW(ev::buildHour(T0, coverage(), [](ev::Builder&) {}));
    EXPECT_ANY_THROW(ev::buildHour(T0, coverage(), [](ev::Builder& b) { b.accepted(fill("1")); }));
    EXPECT_ANY_THROW(ev::buildHour(T0, coverage(), [](ev::Builder& b) {
        b.receive(T0 + ev::HourMs + 300'000 - 1);
    }));
    EXPECT_ANY_THROW(ev::buildHour(T0, coverage(), [](ev::Builder& b) {
        b.receive(T0 + ev::HourMs + 300'000); throw std::runtime_error("damaged source");
    }));
    ev::Builder builder(T0);
    builder.receive(T0 + ev::HourMs + 300'000);
    EXPECT_ANY_THROW(std::move(builder).finish(coverage(flc::Status::Building)));
    EXPECT_ANY_THROW(ev::Builder(T0, uint32_t(ev::HourMs + 1)));
}

TEST(ExecutionEvent, FlcAllHourSlotsRoundTripIncludingEmptyCompletePartialAndUnrecorded) {
    auto day = dayWith({T0, coverage(), {}});
    for (size_t h = 0; h < 24; ++h) {
        ev::Hour hour{T0 + int64_t(h) * ev::HourMs, coverage(), {}};
        if (h == 1) {
            hour.coverage[0] = flc::Status::Partial;
            hour.events.push_back(fill("partial", ev::HourMs));
        }
        if (h == 2) hour.coverage = coverage(flc::Status::Unrecorded);
        day.sections[26 + h] = {true, 0, 42 + h, ev::encodeHour(hour)};
    }
    const auto decoded = flc::parseDayFile(flc::encodeDayFile(day));
    EXPECT_EQ(decoded, day);
    const auto empty = ev::decodeHour(decoded.sections[26].payload, T0);
    EXPECT_TRUE(empty.events.empty()); EXPECT_EQ(empty.coverage, coverage());
    const auto partial = ev::decodeHour(decoded.sections[27].payload, T0 + ev::HourMs);
    EXPECT_EQ(partial.events.size(), 1u); EXPECT_EQ(partial.coverage[0], flc::Status::Partial);
    EXPECT_FALSE(decoded.sections[0].sealed); // absent flow says nothing about event coverage
}

TEST(ExecutionEvent, SubscribeSnapshotFillSurvivesUnrecordedSourceCoverage) {
    // First journal day, first segment opens at 14:00:10. sourceState marks
    // hour 13 Unrecorded, but its subscribe snapshot carries a 13:59:30 fill
    // accepted before that minute's 14:05 seal deadline. Inject the canonical
    // scan's accepted fill and coverage, without opening a journal or server.
    constexpr int64_t HourStart = T0 + 13 * ev::HourMs;
    const auto snapshotFill = fill("snapshot-1", 14 * ev::HourMs - 30'000, 987'654, Side::Sell);
    const auto unrecorded = coverage(flc::Status::Unrecorded);
    const auto hour = ev::buildHour(HourStart, unrecorded, [&](ev::Builder& builder) {
        builder.receive(T0 + 14 * ev::HourMs + 10'000);
        EXPECT_TRUE(builder.accepted(snapshotFill));
        builder.receive(T0 + 14 * ev::HourMs + 300'000);
    });
    const ev::Hour expected{HourStart, unrecorded, {snapshotFill}};
    ASSERT_EQ(hour, expected);
    const auto day = dayWith(hour, 26 + 13);
    const auto decodedDay = flc::parseDayFile(flc::encodeDayFile(day));
    EXPECT_EQ(decodedDay, day);
    EXPECT_EQ(ev::decodeHour(decodedDay.sections[26 + 13].payload, HourStart), expected);
}

TEST(ExecutionEvent, FlcRejectsCorruptTruncatedWrongHourAndInvalidEventMetadata) {
    const auto day = dayWith({T0, coverage(), {fill("1")}});
    const auto bytes = flc::encodeDayFile(day);
    auto broken = bytes; broken.back() ^= 0x80;
    EXPECT_ANY_THROW(flc::parseDayFile(broken));
    repairDay(broken, 26); // good FLC checksums cannot conceal a damaged event payload
    EXPECT_ANY_THROW(flc::parseDayFile(broken));
    EXPECT_ANY_THROW(flc::parseDayFile(std::span(bytes).first(bytes.size() - 1)));
    auto wrong = day; wrong.sections[27] = wrong.sections[26]; wrong.sections[26] = {};
    EXPECT_ANY_THROW(flc::encodeDayFile(wrong));
    wrong = day; wrong.sections[26].summaryLength = 1; EXPECT_ANY_THROW(flc::encodeDayFile(wrong));
    wrong = day; wrong.sections[26].stepExponent = 1; EXPECT_ANY_THROW(flc::encodeDayFile(wrong));
    wrong = day; wrong.sections[26].sealed = false; EXPECT_ANY_THROW(flc::encodeDayFile(wrong));
    // Correct all FLC CRCs after moving a valid hour payload to the wrong slot.
    broken = bytes;
    const auto table = size_t(get(broken, 6, 2));
    std::copy_n(broken.begin() + ptrdiff_t(table + 26 * flc::TableEntryBytes), flc::TableEntryBytes,
                broken.begin() + ptrdiff_t(table + 27 * flc::TableEntryBytes));
    std::fill_n(broken.begin() + ptrdiff_t(table + 26 * flc::TableEntryBytes), flc::TableEntryBytes, 0);
    repairDay(broken, 27);
    EXPECT_ANY_THROW(flc::parseDayFile(broken));
}

TEST(ExecutionEvent, CorruptionTruncationAndForgedPartHeadersAreRejected) {
    const auto part = ev::encodeParts({T0, coverage(), {fill("1")}}).front();
    for (size_t n = 0; n < part.size(); ++n) EXPECT_ANY_THROW(ev::decodePart(std::span(part).first(n))) << n;
    for (size_t n = 0; n < part.size(); ++n) {
        auto bad = part; bad[n] ^= 1; EXPECT_ANY_THROW(ev::decodePart(bad)) << n;
    }
    for (const auto [offset, value, width] : std::vector<std::array<uint64_t, 3>>{
             {4, 2, 2}, {6, 1, 2}, {8, T0 + 1, 8}, {16, 2, 8}, {24, 0, 8}, {32, UINT32_MAX, 4},
             {36, 4, 1}, {96, ev::MaxRawPartBytes + 1, 4}, {100, UINT32_MAX, 4}, {104, 0, 4}}) {
        auto bad = part; put(bad, size_t(offset), value, size_t(width)); repairPart(bad);
        EXPECT_ANY_THROW(ev::decodePart(bad)) << offset;
    }
    auto concat = part;
    const std::vector<uint8_t> frame(part.begin() + ev::PartHeaderBytes, part.end() - 4);
    concat.insert(concat.end() - 4, frame.begin(), frame.end());
    put(concat, 100, frame.size() * 2, 4); repairPart(concat);
    EXPECT_ANY_THROW(ev::decodePart(concat));
}

TEST(ExecutionEvent, MalformedColumnsFailWithValidCompressionAndChecksums) {
    const auto part = ev::encodeParts({T0, coverage(), {fill("1", 1, 0)}}).front();
    const auto raw = rawOf(part);
    auto bad = raw; bad[0] = 0x80; bad.insert(bad.begin() + 1, 0); // noncanonical varint
    EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    bad = raw; bad[2] = 1; // prefix without predecessor
    EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    bad = raw; bad[3] = 127; // suffix outside raw payload
    EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    bad = raw; bad.back() = 3; EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    bad = raw; bad.push_back(0); EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    bad = raw; bad.pop_back(); EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, bad)));
    // Structurally valid columns with forbidden values, written independently.
    for (int scenario = 0; scenario < 6; ++scenario) {
        flc::detail::Out out;
        out.var(scenario == 0 ? uint64_t(ev::HourMs) : 1);
        out.var(scenario == 1 ? 1'000'000 : 0);
        out.var(0); out.var(1); out.fixed('1', 1);
        out.var(scenario == 2 ? 0 : scenario == 3 ? 0x7ff0000000000000 : std::bit_cast<uint64_t>(100.0));
        out.var(scenario == 4 ? 0 : scenario == 5 ? 0x7ff8000000000001 : std::bit_cast<uint64_t>(0.01));
        out.fixed(1, 1);
        EXPECT_ANY_THROW(ev::decodePart(replaceRaw(part, out.b))) << scenario;
    }
}

TEST(ExecutionEvent, CoverageAndHourAssemblyCannotConcealMissingParts) {
    ev::Hour hour{T0, coverage(), {fill("1")}};
    auto part = ev::encodeParts(hour).front();
    auto bad = part; bad[36] = uint8_t(flc::Status::Building); repairPart(bad);
    EXPECT_ANY_THROW(ev::decodePart(bad));
    const auto section = ev::encodeHour(hour);
    for (size_t length = 0; length < section.size(); ++length)
        EXPECT_ANY_THROW(ev::decodeHour(std::span(section).first(length), T0)) << length;
    EXPECT_ANY_THROW(ev::decodeHour(section, T0 + ev::HourMs));
    bad = section; put(bad, 16, 2, 8); EXPECT_ANY_THROW(ev::decodeHour(bad, T0));
    bad = section; put(bad, 24, 0, 4); EXPECT_ANY_THROW(ev::decodeHour(bad, T0));
    bad = section; bad.push_back(0); EXPECT_ANY_THROW(ev::decodeHour(bad, T0));
    EXPECT_ANY_THROW(ev::decodeHour(sectionOf({part, part}, 1), T0));
    hour.coverage[0] = flc::Status::Unrecorded;
    EXPECT_EQ(ev::decodeHour(ev::encodeHour(hour), T0), hour);
    hour.coverage[0] = flc::Status::Building; EXPECT_ANY_THROW(ev::encodeHour(hour));
}

TEST(ExecutionEvent, SwappedAnonymousSameTimestampPartsRequireOrdinalContinuity) {
    const auto first = fill("", 1, 123, Side::Buy, 100, 0.01);
    const auto second = fill("", 1, 123, Side::Sell, 101, 0.02);
    ASSERT_FALSE(ev::less(first, second));
    ASSERT_FALSE(ev::less(second, first)); // sort order cannot detect this swap
    const ev::Hour expected{T0, coverage(), {first, second}};
    std::vector<std::vector<uint8_t>> parts{
        ev::encodeParts({T0, coverage(), {first}}).front(),
        ev::encodeParts({T0, coverage(), {second}}).front()};
    for (size_t i = 0; i < parts.size(); ++i) {
        put(parts[i], 16, i, 8); // firstOrdinal
        put(parts[i], 24, 2, 8); // totalFills
        repairPart(parts[i]);
    }
    EXPECT_EQ(ev::decodeHour(sectionOf(parts, 2), T0), expected);
    std::swap(parts[0], parts[1]); // both part CRCs remain valid
    const auto swapped = sectionOf(parts, 2);
    EXPECT_ANY_THROW(ev::decodeHour(swapped, T0));
    EXPECT_ANY_THROW(ev::validateHour(swapped, T0));
}

TEST(ExecutionEvent, WorstCaseHourExceedsEnvelopeAndSubdividesWithoutTruncation) {
    // Incompressible 192-byte opaque IDs + random mantissas, all in one ns:
    // a time-only subdivision could not handle this hour. No performance claim.
    constexpr size_t Count = 100'000, IdBytes = 192;
    static_assert(ev::MaxPartBytes + 1024 == protocol::chunks::MaxFrameBytes);
    ASSERT_LT(ZSTD_compressBound(ev::MaxRawPartBytes) + ev::PartHeaderBytes + 4, ev::MaxPartBytes);
    ev::Hour hour{T0, coverage(), {}};
    std::mt19937_64 random(232);
    for (size_t i = 0; i < Count; ++i) {
        std::string id(IdBytes, '\0');
        for (auto& c : id) c = char(random() & 255);
        hour.events.push_back(fill(id, 1, 0, i % 2 ? Side::Buy : Side::Sell,
            std::bit_cast<double>((1030ull << 52) | (random() & ((1ull << 52) - 1))),
            std::bit_cast<double>((1000ull << 52) | (random() & ((1ull << 52) - 1)))));
    }
    std::stable_sort(hour.events.begin(), hour.events.end(), ev::less);
    EXPECT_EQ(ev::rawUpperBound(hour.events.front()) * Count, 24'000'000u);
    const auto parts = ev::encodeParts(hour);
    ASSERT_EQ(parts.size(), 3u);
    size_t total = 0, stored = 0;
    for (const auto& bytes : parts) {
        EXPECT_LE(bytes.size(), ev::MaxPartBytes);
        EXPECT_LE(get(bytes, 96, 4), ev::MaxRawPartBytes);
        const auto part = ev::decodePart(bytes);
        EXPECT_EQ(part.firstOrdinal, total); EXPECT_EQ(part.totalFills, Count);
        EXPECT_TRUE(std::equal(part.events.begin(), part.events.end(), hour.events.begin() + ptrdiff_t(total)));
        total += part.events.size(); stored += bytes.size();
    }
    EXPECT_EQ(total, Count); EXPECT_GT(stored, protocol::chunks::MaxFrameBytes);
    const auto day = dayWith(hour);
    ASSERT_GT(day.sections[26].payload.size(), protocol::chunks::MaxFrameBytes);
    const auto decoded = flc::parseDayFile(flc::encodeDayFile(day));
    EXPECT_EQ(ev::decodeHour(decoded.sections[26].payload, T0), hour);
    RecordProperty("raw_upper_bound", 24'000'000);
    RecordProperty("stored_part_bytes", int(stored));
    RecordProperty("part_count", int(parts.size()));
    auto broken = parts;
    broken.erase(broken.begin() + 1); EXPECT_ANY_THROW(ev::decodeHour(sectionOf(broken, Count), T0));
    broken = parts; std::swap(broken[0], broken[1]); EXPECT_ANY_THROW(ev::decodeHour(sectionOf(broken, Count), T0));
    broken = parts; broken[1][36] = uint8_t(flc::Status::Partial); repairPart(broken[1]);
    EXPECT_ANY_THROW(ev::decodeHour(sectionOf(broken, Count), T0));
}
