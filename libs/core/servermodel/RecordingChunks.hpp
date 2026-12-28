#pragma once
#include "Hmc2Store.hpp"
#include "BookRecorder.hpp"
#include "../heatmap/ChunkCodec.hpp"
#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace sentinel::metrics { class Gauge; }
namespace recording {
using ChunkKey = heatmap::ChunkKey;
using ChunkState = heatmap::ChunkState;
// Chunk keys name a stored level (heatmap::chunkSpanMs): minute chunks span a
// UTC hour, 1h chunks a UTC day, 1d chunks kDayChunkDays days. The start must be
// aligned to that span. Throws invalid_argument for an invalid key.
int64_t chunkEndMs(const ChunkKey& key);
// Migration-only mapping from an hmc2.* source id to its HMC2 layer name.
std::string hmc2Layer(const ChunkKey& key);
// Minute chunks only (buildChunk and chunkState throw invalid_argument for a
// rollup level; RollupStore serves those). Sealed states report
// committedThroughMs == chunk end and revision 0.
ChunkState chunkState(const ChunkKey& key, const BookRecorder::Watermarks& watermarks,
                      uint64_t revision);
// Omit watermarks only when the caller knows the entire chunk is committed.
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key);
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key,
                                  const BookRecorder::Watermarks& watermarks);

// Cancellable worker read. A cancelled/partial scan throws; no partial chunk is published.
heatmap::SparseColumns buildChunk(Hmc2Reader& reader, const ChunkKey& key,
                                  const BookRecorder::Watermarks& watermarks, ReadControl& control);

// Accounting shared by the three finished-wire caches. Each admitted allocation
// owns one charge, shared by cache and senders. Eviction/replacement only drops
// the cache's owner; the last sender refunds it, even after cache destruction.
// Entry/node/key overhead is conservatively reserved for that entire lifetime.
// If borrowers fill the budget, new replies bypass the cache (no exemption).
class WireCacheBudget {
public:
    using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
    // The optional gauge outlives all retained buffers, including senders.
    explicit WireCacheBudget(sentinel::metrics::Gauge* gauge = nullptr) : gauge_(gauge) {}
    static bool compact(Bytes& wire, const std::function<void()>& beforeCopy = {});
    static size_t charge(const Bytes& wire, size_t entryOverhead);
    static size_t admissionCharge(const Bytes& wire, size_t entryOverhead);
    // Callers hold their cache lock; only sole cache owners are reclaimable.
    bool canAdmit(size_t limit, size_t charge, size_t reclaimable) const {
        return charge <= limit && bytes() - reclaimable <= limit - charge;
    }
    Bytes retain(Bytes wire, size_t entryOverhead);
    size_t bytes() const { return counter_->load(std::memory_order_relaxed); }
private:
    struct Allocation;
    std::shared_ptr<std::atomic<size_t>> counter_ = std::make_shared<std::atomic<size_t>>(0);
    sentinel::metrics::Gauge* gauge_;
};

// Shared cache of exact encoded sealed SHC1 bytes. Open frames are refused.
class EncodedChunkLru {
    friend struct EncodedChunkLruTestAccess;
public:
    explicit EncodedChunkLru(size_t maxBytes) : maxBytes_(maxBytes) {}
    // Returns the charged cache owner on admission, or the uncached input on bypass.
    std::shared_ptr<const std::vector<uint8_t>> put(std::vector<uint8_t> encoded);
    // Same result as put(heatmap::encodeChunk(frame)). A minute Chunk frame is not
    // decoded again: encodeChunk applies every check decodeChunk makes on its bytes.
    std::shared_ptr<const std::vector<uint8_t>> encodeAndPut(const heatmap::ChunkFrame& frame);
    std::shared_ptr<const std::vector<uint8_t>> get(const ChunkKey& key);
    size_t bytes() const;
    size_t size() const;
private:
    struct Entry { ChunkKey key; std::shared_ptr<const std::vector<uint8_t>> wire; size_t charge; };
    struct Hash {
        size_t operator()(const ChunkKey& key) const;
    };
    mutable std::mutex mutex_;
    size_t maxBytes_ = 0;
    uint64_t generation_ = 0; // publication/eviction generation, under mutex_
    std::function<void()> beforeCompactForTest_;
    bool canAdmit(size_t charge) const;
    std::shared_ptr<const std::vector<uint8_t>> admit(const ChunkKey& key, std::vector<uint8_t> encoded);
    size_t compactions_ = 0;
    WireCacheBudget budget_;
    std::list<Entry> lru_;
    std::unordered_map<ChunkKey, std::list<Entry>::iterator, Hash> entries_;
};
} // namespace recording
