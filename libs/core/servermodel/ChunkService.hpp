#pragma once
#include "RecordingChunks.hpp"
#include "RollupStore.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace recording {
// Error reply for key; strings are truncated to the wire's 255-byte limit.
std::shared_ptr<const std::vector<uint8_t>> chunkErrorFrame(const ChunkKey& key, heatmap::ChunkError code,
                                                            std::string message);
// Serves SHC1 chunk replies (chunk / not_modified / error): minute chunks from
// HMC2 recordings, 1h and 1d chunks from the RollupStore (when one is attached).
// Thread-safe: serve() and availability() run on history workers, each with its
// own thread-local reader; the sealed-chunk LRU is shared and mutex-protected.
class ChunkService {
public:
    using WatermarkFn = std::function<BookRecorder::Watermarks(const std::string& symbol,
                                                               const std::string& layer)>;
    static constexpr size_t kDefaultCacheBytes = 256u * 1024u * 1024u;
    ChunkService(std::filesystem::path root, WatermarkFn watermarks, size_t cacheBytes = kDefaultCacheBytes);
    // Rollup levels are served only once a store is attached (before serving).
    void attachRollups(std::shared_ptr<RollupStore> rollups) { rollups_ = std::move(rollups); }
    const std::shared_ptr<RollupStore>& rollups() const { return rollups_; }

    // Never throws. Returns exact SHC1 bytes: the chunk, NotModified when
    // haveHash equals its content hash, or an Error frame for this key.
    std::shared_ptr<const std::vector<uint8_t>> serve(const ChunkKey& key, uint64_t haveHash);

    // What the server may claim about a series' minutes. Unknown is never empty
    // and a seal needs evidence: the only evidence is a positive cutoff from the
    // watermark function. In production that is ShadowRoller::watermarks: its
    // recorders' committed minutes, or the flat committedThroughMs of a
    // roller.json that ShadowRoller publishes (at startup for every configured
    // product, worker or not, and at each worker attempt) only after
    // roller::loadCheckpoint and validateOutputProduct accept the checkpoint,
    // the checks roll() applies. Known limit (its own item): a checkpoint whose
    // days were rolled out of order can carry a flat cutoff ahead of an
    // unfinished earlier day, and serving trusts it. No wall clock
    // or file listing stands in for it. While Unknown, minute chunks are served
    // open with no scanned range, nothing is sealed or cached, availability
    // reports committed_through_ms 0 and no rollup day closes. No caller needs a
    // closed-archive authority today (the lab's LocalChunkTransport sets its own).
    struct SealAuthority {
        enum class Kind : uint8_t { Unknown, CommittedThrough };
        Kind kind = Kind::Unknown;
        BookRecorder::Watermarks watermarks; // all zero when Unknown; hour field unused
        int64_t committedThroughMs() const { return watermarks.minuteThroughMs; }
    };
    SealAuthority sealAuthority(const std::string& symbol, const std::string& hmc2Layer) const;

    struct LevelAvailability {
        int64_t levelMs = 0, chunkSpanMs = 0, committedThroughMs = 0;
        std::optional<int64_t> oldestMs, latestMs; // bucket starts on disk
    };
    struct SourceAvailability {
        std::string id;
        std::vector<LevelAvailability> levels;
        std::optional<Hmc2Header> latestGrid; // native grid of the newest 1m record
    };
    // Sources with at least one persisted minute for symbol: the minute level,
    // then the rollup levels the store advertises. Throws on read failure.
    std::vector<SourceAvailability> availability(const std::string& symbol);
    // Cheap change detector for availability (recorder mutex and the rollup
    // generation only, no I/O).
    std::vector<int64_t> availabilityFingerprint(const std::string& symbol) const;

    EncodedChunkLru& cache() { return cache_; }

private:
    std::shared_ptr<const std::vector<uint8_t>> serveRollup(const ChunkKey& key, uint64_t haveHash);
    std::filesystem::path root_;
    WatermarkFn watermarks_;
    EncodedChunkLru cache_;
    std::shared_ptr<RollupStore> rollups_;
};
} // namespace recording
