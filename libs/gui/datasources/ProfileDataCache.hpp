#pragma once
// Flow worker only. Slabs own their rows; source chunks remain in the shared
// chunk cache. Selected slabs survive pressure; only unselected sealed slabs
// are LRU-evictable. Availability/epoch/hash identities outlive decoded bodies.
// Deliver sourceChanged for stored chunks and invalidate for revisions/hides
// before composing; unchanged sessions/slabs then need no source-cache lookups.
#include "ProfileSnapshot.hpp"
#include "flow/FlowChunkCache.hpp"
#include "flow/FlowChunkView.hpp"
#include <list>
#include <set>
#include <tuple>

struct ProfileCompositionCancelled {};
class ProfileDataCache {
public:
    explicit ProfileDataCache(size_t budget = 64ull << 20) : budget_(budget) {}
    void live(const std::string& symbol, sentinel::flow::FlowViewBar bar);
    void resetLive();
    void retention(const std::string& symbol, int64_t from);
    void clear();
    void cancelSelection();
    void follow(const std::string& symbol);
    void sourceChanged(const protocol::chunks::Key&);
    void failed(const protocol::chunks::Key&);
    void resetFailures();
    void availability(const protocol::chunks::Availability&);
    bool knows(const std::string& symbol) const { return availability_.contains(symbol); }
    void invalidate(const protocol::chunks::Key&);
    static constexpr size_t PendingBatch = 16;
    std::vector<int64_t> pendingHours(size_t limit = PendingBatch,
        const std::function<bool(int64_t)>& blocked = {}) const;
    size_t invalidationCount() const { return invalidations_.size(); }
    ProfileSnapshot compose(const sentinel::profile::Grid&, const std::vector<sentinel::profile::ProfileSpec>&,
                            sentinel::flow::FlowChunkCache&, const std::function<bool()>& cancelled = {});
    size_t bytes() const { return bytes_; }
    // client.mem, flow worker only: no allocation or locks. Slab bytes reuse the
    // budget's capacity-based estimate (including source vectors/node overhead).
    // The other fields count vector backing storage only, excluding map nodes,
    // strings, shared_ptr controls, GUI snapshot shells and downstream geometry.
    // Only cache-held bodies count; older snapshots retained externally are excluded.
    struct MemoryApprox {
        size_t slabBytes = 0, slabBudget = 0;
        size_t foldedBytes = 0; // result timeCount/buy/sell, firstHour and revisions
        size_t prefixBytes = 0; // same arrays, only prefixes distinct from their result
        size_t periodBytes = 0; // ProfilePeriod vector and each period's RowRange vector
        size_t liveRowBytes = 0, liveNotableBytes = 0; // retained live FlowBar vectors
        size_t totalBytes() const {
            return slabBytes + foldedBytes + prefixBytes + periodBytes + liveRowBytes + liveNotableBytes;
        }
    };
    MemoryApprox approxMemory() const;
    // Naked levels are scanned only while on (off by default); the clock picks the finished
    // sessions (empty: the wall clock).
    void setLevels(bool on) { levels_ = on; }
    void setClock(std::function<int64_t()> clock) { clock_ = std::move(clock); }
    size_t size() const { return slabs_.size(); }
    void setBudget(size_t bytes);
private:
    using Key = std::tuple<std::string, int64_t, int64_t, int64_t, int64_t, int64_t>; // grid, start, length
    using HourKey = std::pair<std::string, int64_t>;
    struct Source {
        int64_t hour = 0;
        uint64_t hash = 0, epoch = 0, liveRevision = 0, invalidation = 0;
        int64_t unrecordedBefore = 0;
        bool readable = false, listed = false;
        bool operator==(const Source&) const = default;
    };
    struct Node {
        std::shared_ptr<const sentinel::profile::Slab> slab;
        std::vector<Source> sources;
        size_t bytes = 0;
        std::list<Key>::iterator lru;
    };
    struct Folded {
        ProfileResult result;
        std::shared_ptr<const sentinel::profile::Profile> prefix;
        bool unrecorded = false;
    };
    std::map<Key, Node> slabs_;
    std::set<Key> selected_;
    std::set<int64_t> pending_;
    std::map<std::string, protocol::chunks::Availability> availability_;
    std::map<HourKey, uint64_t> invalidations_, failed_;
    std::string followed_;
    std::set<int64_t> dirtyHours_;
    bool dirtyAll_ = true;
    std::optional<sentinel::profile::Grid> activeGrid_;
    std::vector<sentinel::profile::ProfileSpec> activeSpecs_;
    std::list<Key> lru_;
    std::map<Key, Folded> results_;
    std::map<HourKey, sentinel::flow::FlowViewBar> live_;
    std::map<HourKey, uint64_t> liveRevisions_;
    std::set<HourKey> retiredHours_;
    std::map<std::string, int64_t> liveFrom_;
    size_t budget_, bytes_ = 0;
    uint64_t revision_ = 0, folds_ = 0, builds_ = 0, revalidations_ = 0, levelScans_ = 0;
    bool levels_ = false;
    std::function<int64_t()> clock_;
    std::shared_ptr<const sentinel::profile::Slab> slab(const sentinel::profile::Grid&,
        int64_t start, int64_t len, sentinel::flow::FlowChunkCache&);
    ProfileResult fold(const sentinel::profile::Grid&, const sentinel::profile::ProfileSpec&,
                       const std::vector<const sentinel::profile::Slab*>&);
    bool dirty(int64_t from, int64_t to) const;
    int64_t oldest(const std::string&) const;
    ProfileResult unrecorded(const sentinel::profile::Grid&, const sentinel::profile::ProfileSpec&);
    void evict();
    void nakedLevels(const sentinel::profile::Grid&, ProfileSnapshot&);
    void discardProvisional(const std::set<Key>& selected);
};
