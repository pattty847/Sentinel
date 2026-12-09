#pragma once
#include "profile/ProfileTicks.hpp"
#include "flow/FlowChunkCache.hpp"
#include "protocol/ChunkReply.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "protocol/FlowChunkWire.hpp"
namespace profile_fixture {
namespace p = sentinel::profile;
namespace f = sentinel::flow;
namespace w = protocol::chunks;
inline constexpr int64_t T = 1796083200000LL, M = p::MinuteMs, H = p::HourMs, D = 24 * H; // Dec 1 2026
inline const auto Grid = *p::productGrid("BTC-USD");
inline w::Key key(int64_t t) { return {"coinbase:BTC-USD", "flow.rows", M, 1, t}; }
inline f::FlowBar bar(int64_t t, int64_t buy = 3, int64_t sell = 2, int64_t row = 50000) {
    f::FlowBar b;
    b.startMs = t; b.timeframeMs = M; b.priceScale = Grid.priceScale; b.baseScale = Grid.baseScale;
    b.quoteScale = 100'000'000; b.nativeTick = 1;
    b.open = b.high = b.low = b.close = double(row); b.lowRow = row;
    b.baseVolume = buy + sell; b.buyVol = buy; b.sellVol = sell; b.delta = buy - sell;
    b.quoteVolume = b.baseVolume * row; b.count = 2;
    b.rows = {{0, sell, buy, 1, 1}};
    return b;
}
inline w::ReplyPtr reply(const w::Key& k, int64_t buy = 3, uint64_t epoch = 1,
                        f::chunks::Status coverage = f::chunks::Status::Complete, int64_t row = 50000) {
    auto r = std::make_shared<w::Reply>(); auto& frame = r->frame;
    frame.key = k; frame.epoch = epoch; frame.endMs = frame.committedThroughMs = k.startMs + H;
    std::vector<f::FlowBar> bars;
    if (coverage != f::chunks::Status::Unrecorded)
        for (auto t = k.startMs; t < k.startMs + H; t += M) bars.push_back(bar(t, buy, 2, row));
    auto data = f::chunks::fromBars(bars, M, k.startMs, 60);
    data.coverage = {{0, 60, coverage}};
    frame.payload = f::chunks::encode(data); frame.contentHash = w::contentHash(frame);
    r->body = std::make_shared<const f::chunks::FlowChunk>(f::chunks::decode(frame.payload, k, 60, epoch));
    r->wireBytes = w::encode(frame).size() + 14;
    return r;
}
inline void put(f::FlowChunkCache& cache, int64_t t, int64_t buy = 3, uint64_t epoch = 1,
                f::chunks::Status status = f::chunks::Status::Complete, int64_t row = 50000) {
    const auto r = reply(key(t), buy, epoch, status, row);
    cache.put(key(t), r->body, epoch, r->frame.contentHash);
}
inline w::Availability available(int64_t from, int64_t to, int64_t liveFrom = T, uint64_t epoch = 1) {
    recording::FlowChunkStore::Snapshot s; s.epoch = epoch; s.liveFromMs = liveFrom;
    if (from < to) s.levels[0] = {{from, to}};
    return w::parseAvailability(protocol::flowchunks::availability("coinbase:BTC-USD", s));
}
}
