#pragma once
// Flow worker only. Slabs own their rows; source chunks remain in the shared
// chunk cache. Sealed slabs are LRU-evictable; provisional slabs are discarded
// only when their selection is cancelled. Revisions replace, never accumulate.
#include "ProfileSnapshot.hpp"
#include "flow/FlowChunkCache.hpp"
#include "flow/FlowChunkView.hpp"
#include <list>
#include <set>
#include <tuple>

class ProfileDataCache {
public:
    explicit ProfileDataCache(size_t budget = 64ull << 20) : budget_(budget) {}
    void live(const std::string& symbol, sentinel::flow::FlowViewBar bar);
    void resetLive();
    void retention(const std::string& symbol, int64_t from);
    void clear();
    void cancelSelection();
    ProfileSnapshot compose(const sentinel::profile::Grid&, const std::vector<sentinel::profile::ProfileSpec>&,
                            sentinel::flow::FlowChunkCache&);
    size_t bytes() const { return bytes_; }
    size_t size() const { return slabs_.size(); }
    void setBudget(size_t bytes);
private:
    using Key = std::tuple<std::string, int64_t, int64_t, int64_t, int64_t, int64_t>; // grid, start, length
    using HourKey = std::pair<std::string, int64_t>;
    struct Source {
        int64_t hour = 0;
        uint64_t hash = 0, epoch = 0, liveRevision = 0;
        bool readable = false;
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
    };
    std::map<Key, Node> slabs_;
    std::list<Key> lru_;
    std::map<Key, Folded> results_;
    std::map<HourKey, sentinel::flow::FlowViewBar> live_;
    std::map<HourKey, uint64_t> liveRevisions_;
    std::set<HourKey> retiredHours_;
    std::map<std::string, int64_t> liveFrom_;
    size_t budget_, bytes_ = 0;
    uint64_t revision_ = 0, folds_ = 0, builds_ = 0;
    std::shared_ptr<const sentinel::profile::Slab> slab(const sentinel::profile::Grid&,
        int64_t start, int64_t len, sentinel::flow::FlowChunkCache&);
    ProfileResult fold(const sentinel::profile::Grid&, const sentinel::profile::ProfileSpec&,
                       const std::vector<const sentinel::profile::Slab*>&);
    void evict();
    void discardProvisional(const std::set<Key>& selected);
};
