#pragma once
#include "Pipe.hpp"
#include "servermodel/BookRecorder.hpp"
#include <map>
#include <tuple>
#include <unordered_map>

namespace sentinel::hl {
struct Order {
    int64_t price, size;
    Owner owner;
    int64_t ts;
};
using Key = std::pair<int, int64_t>; // side (-1 ask, +1 bid), price
using Levels = std::map<Key, int64_t>;
using Orders = std::unordered_map<uint64_t, Order>;
using Bucket = std::tuple<std::string, uint64_t, uint64_t>; // channel, epoch, UTC hour since Unix epoch
struct Counts {
    uint64_t unknown{}, known{}, added{}, low{}, updates{}, price{}, side{}, owner{}, time{};
    uint64_t reduced{}, same{}, grew{}, invalid{}, snapshotRows{};
};
struct Result {
    // A gap and a replacement snapshot can share a unit. Report both transitions.
    bool dropped{};
    enum class Change { Ignored, Invalid, Snapshot, Update } change = Change::Ignored;
    Levels batch;
};

std::vector<recording::Level> toLevels(const Levels&);

class L4Reducer {
public:
    Result apply(const Unit&);
    bool usable() const { return usable_; }
    const Orders& orders() const { return orders_; }
    const Levels& levels() const { return levels_; }
    const auto& counters() const { return counters_; }
    uint64_t ignored() const { return ignored_; }

private:
    bool usable_ = false;
    uint64_t ignored_ = 0;
    std::optional<uint64_t> high_;
    Orders orders_;
    Levels levels_;
    std::map<Bucket, Counts> counters_;
    void drop(Result&);
    bool plan(const Frame&, Levels&) const;
    void commit(const Frame&, const Levels&, Counts&);
};
} // namespace sentinel::hl
