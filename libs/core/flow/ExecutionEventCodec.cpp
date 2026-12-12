// See ExecutionEventCodec.hpp for the versioned section and column layout.
#include "ExecutionEventCodec.hpp"
#include "FlowChunkPrimitives.hpp"
#include <algorithm>
#include <bit>
#include <limits>
#include <optional>
#include <zstd.h>

namespace sentinel::flow::events {
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
namespace {
using chunks::detail::In;
using chunks::detail::Out;
void require(bool condition, const char* message) { if (!condition) In::fail(message); }
void magic(Out& out, const char* value) {
    for (size_t i = 0; i < 4; ++i) out.fixed(uint8_t(value[i]), 1);
    out.fixed(1, 2); out.fixed(0, 2);
}
void magic(In& in, const char* value) {
    for (size_t i = 0; i < 4; ++i) require(in.fixed(1) == uint8_t(value[i]), "event magic");
    require(in.fixed(2) == 1 && in.fixed(2) == 0, "event version/flags");
}
std::vector<uint8_t> columns(std::span<const ExecutionEvent> events, int64_t startMs) {
    Out raw;
    int64_t previousMs = startMs;
    for (const auto& e : events) { raw.var(uint64_t(e.exchangeMs - previousMs)); previousMs = e.exchangeMs; }
    for (const auto& e : events) raw.var(uint64_t(e.exchangeNs % 1'000'000));
    std::string_view previousId;
    for (const auto& e : events) {
        size_t prefix = 0;
        while (prefix < std::min(previousId.size(), e.id.size()) && previousId[prefix] == e.id[prefix]) ++prefix;
        raw.var(prefix); raw.var(e.id.size() - prefix);
        raw.b.insert(raw.b.end(), e.id.begin() + ptrdiff_t(prefix), e.id.end());
        previousId = e.id;
    }
    for (auto field : {&ExecutionEvent::price, &ExecutionEvent::size}) {
        uint64_t previous = 0;
        for (const auto& e : events) {
            const auto bits = std::bit_cast<uint64_t>(e.*field);
            raw.var(bits ^ previous); previous = bits;
        }
    }
    for (const auto& e : events) raw.fixed(uint8_t(e.side), 1);
    return std::move(raw.b);
}
std::vector<uint8_t> encodePart(const Hour& hour, size_t first, size_t count) {
    const auto raw = columns(std::span(hour.events).subspan(first, count), hour.startMs);
    require(raw.size() <= MaxRawPartBytes, "event raw size");
    std::vector<uint8_t> compressed(ZSTD_compressBound(raw.size()));
    const auto n = ZSTD_compress(compressed.data(), compressed.size(), raw.data(), raw.size(), 3);
    require(!ZSTD_isError(n), "event compression");
    compressed.resize(n);
    Out out;
    magic(out, "EEP1");
    out.fixed(uint64_t(hour.startMs), 8); out.fixed(first, 8); out.fixed(hour.events.size(), 8);
    out.fixed(count, 4);
    for (auto s : hour.coverage) out.fixed(uint8_t(s), 1);
    out.fixed(raw.size(), 4); out.fixed(compressed.size(), 4); out.fixed(chunks::crc32(raw), 4);
    out.b.insert(out.b.end(), compressed.begin(), compressed.end());
    out.fixed(chunks::crc32(out.b), 4);
    require(out.b.size() <= MaxPartBytes, "event part size");
    return std::move(out.b);
}
void readColumns(Part& part, std::span<const uint8_t> raw, size_t count) {
    // Counts and reconstructed IDs are bounded BEFORE allocation, including
    // prefix-compressed identities that could otherwise amplify a tiny frame.
    require(count <= raw.size() / 7 && count <= MaxRawPartBytes / 48, "event count");
    part.events.resize(count);
    In in{raw};
    int64_t previousMs = part.startMs;
    for (auto& e : part.events) {
        const auto delta = in.var();
        require(delta < uint64_t(part.startMs + HourMs - previousMs), "event ms delta");
        e.exchangeMs = previousMs += int64_t(delta);
    }
    for (auto& e : part.events) {
        const auto ns = in.var();
        require(ns < 1'000'000, "event ns remainder");
        e.exchangeNs = e.exchangeMs * 1'000'000 + int64_t(ns);
    }
    std::string_view previousId;
    size_t budget = MaxRawPartBytes - count * 48;
    for (auto& e : part.events) {
        const auto prefix = in.var(), suffix = in.var();
        require(prefix <= previousId.size() && prefix <= budget && suffix <= budget - prefix &&
                suffix <= raw.size() - in.p, "event ID length");
        e.id.assign(previousId.substr(0, size_t(prefix)));
        e.id.append(reinterpret_cast<const char*>(raw.data() + in.p), size_t(suffix));
        in.p += size_t(suffix); budget -= size_t(prefix + suffix); previousId = e.id;
    }
    for (auto field : {&ExecutionEvent::price, &ExecutionEvent::size}) {
        uint64_t previous = 0;
        for (auto& e : part.events) { previous ^= in.var(); e.*field = std::bit_cast<double>(previous); }
    }
    for (auto& e : part.events) e.side = Side(in.fixed(1));
    require(in.p == raw.size(), "event column trailing bytes");
    for (const auto& e : part.events) validateEvent(e, part.startMs, part.coverage);
    require(std::is_sorted(part.events.begin(), part.events.end(), less), "event ordering");
}
Hour readHour(std::span<const uint8_t> bytes, int64_t expectedStartMs, bool retain) {
    validateHourKey(expectedStartMs);
    In in{bytes};
    magic(in, "EEH1");
    require(in.fixed(8) == uint64_t(expectedStartMs), "event hour key");
    const auto total = in.fixed(8), parts = in.fixed(4);
    require(parts > 0 && parts <= (bytes.size() - in.p) / (4 + PartHeaderBytes + 4), "event part count");
    Hour hour{expectedStartMs, {}, {}};
    uint64_t next = 0;
    std::optional<ExecutionEvent> previous;
    for (uint64_t i = 0; i < parts; ++i) {
        const auto length = in.fixed(4);
        require(length <= bytes.size() - in.p, "event part truncated");
        auto part = decodePart(bytes.subspan(in.p, size_t(length)));
        in.p += size_t(length);
        require(part.startMs == expectedStartMs && part.firstOrdinal == next && part.totalFills == total,
                "event part identity");
        if (!i) hour.coverage = part.coverage;
        require(part.coverage == hour.coverage, "event coverage mismatch");
        require(!part.events.empty() || (parts == 1 && total == 0), "event empty part");
        if (!part.events.empty()) {
            require(!previous || !less(part.events.front(), *previous), "event part ordering");
            previous = part.events.back();
        }
        next += part.events.size(); // decodePart checks count <= total - first.
        if (retain) hour.events.insert(hour.events.end(), std::make_move_iterator(part.events.begin()),
                                       std::make_move_iterator(part.events.end()));
    }
    require(next == total && in.p == bytes.size(), "event hour length/count");
    return hour;
}
} // namespace

size_t rawUpperBound(const ExecutionEvent& event) {
    require(event.id.size() <= std::numeric_limits<size_t>::max() - 48, "event identity size");
    return 48 + event.id.size();
}
std::vector<std::vector<uint8_t>> encodeParts(const Hour& hour) {
    validateHourKey(hour.startMs);
    validateCoverage(hour.coverage);
    require(std::is_sorted(hour.events.begin(), hour.events.end(), less), "event ordering");
    for (const auto& e : hour.events) validateEvent(e, hour.startMs, hour.coverage);
    std::vector<std::vector<uint8_t>> parts;
    size_t first = 0, bound = 0;
    for (size_t i = 0; i < hour.events.size(); ++i) {
        const auto size = rawUpperBound(hour.events[i]);
        require(size <= MaxRawPartBytes, "event identity exceeds part");
        if (size > MaxRawPartBytes - bound) {
            parts.push_back(encodePart(hour, first, i - first)); first = i; bound = 0;
        }
        bound += size;
    }
    parts.push_back(encodePart(hour, first, hour.events.size() - first));
    return parts;
}
Part decodePart(std::span<const uint8_t> bytes) {
    require(bytes.size() >= PartHeaderBytes + 4 && bytes.size() <= MaxPartBytes, "event part length");
    In crc{bytes.last(4)};
    require(chunks::crc32(bytes.first(bytes.size() - 4)) == crc.fixed(4), "event part crc");
    In in{bytes};
    magic(in, "EEP1");
    Part part;
    part.startMs = int64_t(in.fixed(8)); validateHourKey(part.startMs);
    part.firstOrdinal = in.fixed(8); part.totalFills = in.fixed(8);
    const auto count = in.fixed(4);
    require(part.firstOrdinal <= part.totalFills && count <= part.totalFills - part.firstOrdinal, "event ordinal");
    for (auto& status : part.coverage) status = chunks::Status(in.fixed(1));
    validateCoverage(part.coverage);
    const auto rawSize = in.fixed(4), packedSize = in.fixed(4), rawCrc = in.fixed(4);
    require(rawSize <= MaxRawPartBytes && packedSize == bytes.size() - PartHeaderBytes - 4, "event lengths");
    const auto packed = bytes.subspan(in.p, size_t(packedSize));
    require(ZSTD_getFrameContentSize(packed.data(), packed.size()) == rawSize &&
            ZSTD_findFrameCompressedSize(packed.data(), packed.size()) == packedSize, "event zstd frame");
    std::vector<uint8_t> raw(size_t(rawSize), uint8_t{});
    const auto n = ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size());
    require(!ZSTD_isError(n) && n == rawSize && chunks::crc32(raw) == rawCrc, "event decompression/crc");
    readColumns(part, raw, size_t(count));
    return part;
}
std::vector<uint8_t> encodeHour(const Hour& hour) {
    const auto parts = encodeParts(hour);
    require(parts.size() <= UINT32_MAX, "event too many parts");
    Out out;
    magic(out, "EEH1"); out.fixed(uint64_t(hour.startMs), 8); out.fixed(hour.events.size(), 8); out.fixed(parts.size(), 4);
    for (const auto& part : parts) {
        require(part.size() + 4 <= UINT32_MAX - out.b.size(), "event section exceeds FLC size");
        out.fixed(part.size(), 4); out.b.insert(out.b.end(), part.begin(), part.end());
    }
    return std::move(out.b);
}
Hour decodeHour(std::span<const uint8_t> bytes, int64_t expectedStartMs) { return readHour(bytes, expectedStartMs, true); }
void validateHour(std::span<const uint8_t> bytes, int64_t expectedStartMs) { (void)readHour(bytes, expectedStartMs, false); }
} // namespace sentinel::flow::events
