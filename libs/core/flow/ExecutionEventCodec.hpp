#pragma once
// Version 1 event format (all fixed integers little endian; varints canonical
// unsigned LEB128). Reserved FLC entries 26+h contain an EEH1 hour section:
// magic[4], version:u16=1, flags:u16=0, hourStartMs:u64, totalFills:u64,
// partCount:u32, followed by partCount repetitions of (partBytes:u32, EEP1).
// EEP1: magic[4], version:u16=1, flags:u16=0, hourStartMs:u64,
// firstOrdinal:u64, totalFills:u64, fillCount:u32, coverage[60]:u8 (Status 1..3),
// rawBytes:u32, zstdBytes:u32, rawCrc32:u32, one zstd frame, partCrc32:u32.
// partCrc32 covers everything preceding it, including metadata; FLC also checks
// its section CRC. Every part repeats identical hour coverage and totalFills.
// Coverage and accepted-fill membership are independent, as in flow: an
// Unrecorded minute may contain accepted fills from a later subscribe snapshot.
// Parts concatenate by ordinal with no holes/overlap; even an empty hour has
// one part. An ordinal split can divide identical timestamps and sweeps without
// losing identity. Consumers must assemble all parts before adopting the hour.
//
// Decompressed columns, each fillCount values, in this order:
// 1. exchangeMs unsigned delta (initial value hourStartMs),
// 2. ns remainder within that ms (0..999999),
// 3. ID common-prefix length against previous ID, suffix length, suffix bytes,
// 4. IEEE-754 price bits XOR previous bits as varint (initial bits 0),
// 5. IEEE-754 base-size bits XOR previous bits as varint (initial bits 0),
// 6. aggressor side:u8 (0 unknown, 1 buy, 2 sell).
// Previous values reset at every part. There is no quantization or selection.
// Because section bytes depend on the zstd version, rebuild comparisons must
// compare semantic metadata plus either decoded fills or corresponding parts' rawCrc32
// instead of compressed section bytes.
//
// Conservative raw bound per fill = 48 + ID bytes (4 ms + 3 ns + two 10-byte
// ID lengths + two 10-byte XORs + 1 side). Split on this bound at 8 MiB raw;
// zstd's worst-case bound plus part metadata fits below 16 MiB minus 1024 bytes
// reserved for a future envelope. An hour can exceed 16 MiB: the FLC section
// retains ALL its parts, up to the FLC u32 file-size limit. A single identity too
// large for one part, or a day beyond u32 size, fails explicitly, never truncates.
// This is an on-disk codec only; it does not enable any wire channel.
#include "ExecutionEvent.hpp"

namespace sentinel::flow::events {
inline constexpr size_t MaxRawPartBytes = 8u * 1024u * 1024u;
inline constexpr size_t MaxPartBytes = 16u * 1024u * 1024u - 1024u;
inline constexpr size_t PartHeaderBytes = 108;
struct Part {
    int64_t startMs = 0;
    uint64_t firstOrdinal = 0, totalFills = 0;
    Coverage coverage{};
    std::vector<ExecutionEvent> events;
};
size_t rawUpperBound(const ExecutionEvent& event);
std::vector<std::vector<uint8_t>> encodeParts(const Hour& hour);
Part decodePart(std::span<const uint8_t> bytes);
std::vector<uint8_t> encodeHour(const Hour& hour);
Hour decodeHour(std::span<const uint8_t> bytes, int64_t expectedStartMs);
// Same semantic validation as decodeHour, retaining at most one decoded part.
void validateHour(std::span<const uint8_t> bytes, int64_t expectedStartMs);
} // namespace sentinel::flow::events
