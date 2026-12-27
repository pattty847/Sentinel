#include "RecordingChunks.hpp"
#include "../heatmap/RecordingLoader.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <algorithm>
#include <stdexcept>

namespace recording {
struct WireCacheBudget::Allocation {
    std::shared_ptr<std::atomic<size_t>> counter;
    Bytes wire;
    size_t charged;
    sentinel::metrics::Gauge* gauge;
    Allocation(std::shared_ptr<std::atomic<size_t>> count, Bytes bytes, size_t amount, sentinel::metrics::Gauge* metric)
        : counter(std::move(count)), wire(std::move(bytes)), charged(amount), gauge(metric) {
        counter->fetch_add(charged, std::memory_order_relaxed);
        if (gauge) gauge->add(double(charged));
    }
    ~Allocation() {
        wire.reset(); // free the buffer before making its budget available again
        counter->fetch_sub(charged, std::memory_order_relaxed);
        if (gauge) gauge->add(-double(charged));
    }
};
bool WireCacheBudget::compact(Bytes& wire, const std::function<void()>& beforeCopy) {
    // Like the HMC2 replay cache, copy only when capacity is more than twice size.
    if (wire->capacity() - wire->size() > wire->size()) {
        if (beforeCopy) beforeCopy();
        wire = std::make_shared<const std::vector<uint8_t>>(*wire);
        return true;
    }
    return false;
}
size_t WireCacheBudget::charge(const Bytes& wire, size_t entryOverhead) {
    // Both shared allocations, including a control-block allowance for each.
    return wire->capacity() + sizeof(std::vector<uint8_t>) + sizeof(Allocation) +
           6 * sizeof(void*) + entryOverhead;
}
size_t WireCacheBudget::admissionCharge(const Bytes& wire, size_t entryOverhead) {
    // Decide admission before allocating a compact copy; retain still charges actual capacity.
    const auto slack = wire->capacity() - wire->size();
    return charge(wire, entryOverhead) - (slack > wire->size() ? slack : 0);
}
WireCacheBudget::Bytes WireCacheBudget::retain(Bytes wire, size_t entryOverhead) {
    const auto amount = charge(wire, entryOverhead);
    auto allocation = std::make_shared<Allocation>(counter_, std::move(wire), amount, gauge_);
    const auto* data = allocation->wire.get();
    return Bytes(std::move(allocation), data);
}

std::string hmc2Layer(const ChunkKey& key) {
    const auto* source = heatmap::findChunkSource(key.source);
    if (!source) throw std::invalid_argument("unknown recording chunk source");
    return std::string(source->hmc2Layer);
}
int64_t chunkEndMs(const ChunkKey& key) {
    const int64_t span = heatmap::chunkSpanMs(key.source, key.levelMs);
    if (!span || key.symbol.empty() || key.startMs < kHmc2MinMs || !heatmap::isChunkStart(key.levelMs, key.startMs) || key.startMs > kHmc2EndMs - span)
        throw std::invalid_argument("invalid recording chunk key");
    return key.startMs + span;
}
namespace {
int64_t throughFor(const ChunkKey& key, const BookRecorder::Watermarks& watermarks) {
    (void)chunkEndMs(key);
    // Rollup levels (1h, 1d) are derived from minutes by RollupStore; the
    // recorder's own hour files are not a chunk source.
    if (key.levelMs != heatmap::kMinuteMs)
        throw std::invalid_argument("recording chunks are minute chunks; rollup levels come from RollupStore");
    return watermarks.minuteThroughMs;
}
heatmap::SparseColumns buildUntil(Hmc2Reader& reader, const ChunkKey& key, int64_t committedThroughMs, ReadControl& control) {
    if (!control.poll()) throw std::runtime_error("recording chunk scan cancelled");
    const auto end = chunkEndMs(key);
    const auto scanEnd = committedThroughMs <= key.startMs ? key.startMs :
                         committedThroughMs >= end ? end :
                         floorDiv(committedThroughMs, key.levelMs) * key.levelMs;
    const auto layer = hmc2Layer(key);
    heatmap::SparseColumns out{key.symbol, layer, key.levelMs, key.startMs, end};
    const auto scan = reader.visit(key.symbol, layer, key.levelMs, key.startMs, scanEnd,
        [&](const Hmc2Record& record) {
            if (record.observedMs) out.columns.push_back(heatmap::fromRecording(record));
        }, control);
    // A partial scan is never represented as a complete chunk. Retain the
    // reader's exact proven prefix even on future bounded-read call sites.
    if (scan.scannedEndMs > scan.scannedStartMs)
        out.scannedRanges.push_back({scan.scannedStartMs, scan.scannedEndMs});
    if (scan.status != ReadStatus::Complete || scan.scannedStartMs != key.startMs ||
        scan.scannedEndMs != scanEnd)
        throw std::runtime_error("recording chunk scan incomplete");
    heatmap::validate(out);
    return out;
}
} // namespace
ChunkState chunkState(const ChunkKey& key, const BookRecorder::Watermarks& watermarks,
                      uint64_t revision) {
    const auto end = chunkEndMs(key);
    const auto through = throughFor(key, watermarks);
    const bool sealed = through >= end;
    // A sealed chunk's header is independent of how far the recorder has moved on,
    // so its bytes and content hash are stable for not_modified and caches.
    return {sealed, sealed ? end : through, sealed ? 0 : revision};
}
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key) {
    ReadControl control;
    return buildUntil(reader, key, throughFor(key, {chunkEndMs(key), 0}), control);
}
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key,
                                  const BookRecorder::Watermarks& watermarks) {
    ReadControl control;
    return buildChunk(reader, key, watermarks, control);
}
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key,
                                  const BookRecorder::Watermarks& watermarks, ReadControl& control) {
    return buildUntil(reader, key, throughFor(key, watermarks), control);
}
size_t EncodedChunkLru::Hash::operator()(const ChunkKey& key) const {
    size_t h = std::hash<std::string>{}(key.symbol);
    auto mix = [&](size_t v) { h ^= v + size_t(0x9e3779b97f4a7c15ULL) + (h << 6) + (h >> 2); };
    mix(std::hash<std::string>{}(key.source));
    mix(std::hash<int64_t>{}(key.levelMs));
    mix(std::hash<int64_t>{}(key.startMs));
    return h;
}
bool EncodedChunkLru::canAdmit(size_t charge) const {
    if (charge > maxBytes_) return false;
    if (budget_.canAdmit(maxBytes_, charge, 0)) return true;
    size_t reclaimable = 0;
    for (const auto& entry : lru_)
        if (entry.wire.use_count() == 1) reclaimable += entry.charge;
    return budget_.canAdmit(maxBytes_, charge, reclaimable);
}
std::shared_ptr<const std::vector<uint8_t>> EncodedChunkLru::put(std::vector<uint8_t> encoded) {
    const auto frame = heatmap::decodeChunk(encoded);
    if (!frame.state.sealed)
        throw std::invalid_argument("only sealed recording chunks can be cached");
    return admit(frame.key, std::move(encoded));
}
std::shared_ptr<const std::vector<uint8_t>> EncodedChunkLru::encodeAndPut(const heatmap::ChunkFrame& frame) {
    auto encoded = heatmap::encodeChunk(frame);
    // Other kinds and rollup levels (composed numerators) keep the full decode.
    if (frame.kind != heatmap::ChunkKind::Chunk || frame.key.levelMs != heatmap::kMinuteMs)
        return put(std::move(encoded));
    if (!frame.state.sealed)
        throw std::invalid_argument("only sealed recording chunks can be cached");
    // Fresh strings: the charge counts key capacity, as it does for a decoded key.
    return admit({std::string(frame.key.symbol.data(), frame.key.symbol.size()),
                  std::string(frame.key.source.data(), frame.key.source.size()),
                  frame.key.levelMs, frame.key.startMs}, std::move(encoded));
}
std::shared_ptr<const std::vector<uint8_t>> EncodedChunkLru::admit(const ChunkKey& key, std::vector<uint8_t> encoded) {
    auto wire = std::make_shared<const std::vector<uint8_t>>(std::move(encoded));
    // List node, hash node/bucket allowance, and the two copies of the key.
    const auto overhead = sizeof(Entry) + sizeof(decltype(entries_)::value_type) +
        8 * sizeof(void*) + 2 * (key.symbol.capacity() + key.source.capacity() + 2);
    auto charge = WireCacheBudget::admissionCharge(wire, overhead);
    std::unique_lock lock(mutex_);
    if (!canAdmit(charge)) return wire;
    const auto generation = generation_;
    lock.unlock();
    const bool compacted = WireCacheBudget::compact(wire, beforeCompactForTest_);
    charge = WireCacheBudget::charge(wire, overhead);
    lock.lock();
    if (compacted) ++compactions_;
    // A concurrent publisher wins. New borrowers may also remove reclaimable bytes.
    if (generation != generation_ || !canAdmit(charge)) return wire;
    ++generation_;
    if (auto it = entries_.find(key); it != entries_.end()) {
        lru_.erase(it->second);
        entries_.erase(it);
    }
    for (auto it = lru_.end(); it != lru_.begin() && budget_.bytes() > maxBytes_ - charge;) {
        --it;
        if (it->wire.use_count() != 1) continue;
        entries_.erase(it->key);
        it = lru_.erase(it);
    }
    // Do not leave a former large bucket array behind after evicting tiny frames.
    // The per-entry allowance covers up to four buckets plus the two node links.
    if (entries_.bucket_count() > 4 * entries_.size()) entries_.rehash(2 * entries_.size());
    if (budget_.bytes() > maxBytes_ - charge) return wire;
    wire = budget_.retain(std::move(wire), overhead);
    lru_.push_front({key, wire, charge});
    try { entries_.emplace(key, lru_.begin()); }
    catch (...) { lru_.pop_front(); throw; }
    return wire;
}
std::shared_ptr<const std::vector<uint8_t>> EncodedChunkLru::get(const ChunkKey& key) {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return {};
    lru_.splice(lru_.begin(), lru_, it->second);
    return lru_.front().wire;
}
size_t EncodedChunkLru::bytes() const { return budget_.bytes(); }
size_t EncodedChunkLru::size() const { std::lock_guard lock(mutex_); return entries_.size(); }
} // namespace recording
