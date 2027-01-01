#pragma once
// Where the live 1 BTC groups sit on the chart. Every delivered group owns one
// equal slot, and every coalesced unpriced range between two shown groups owns
// one slot with nothing in it. A slot is a place on the screen only: it has no
// execution count, rank, trade ID, duration or time, and an unpriced slot says
// nothing about how many groups are missing. Slots are never derived from an
// ID by division. Groups are found by lookup, in both directions.
//
// The worker delivers one consecutive run of groups and every hour's facts.
// Groups it holds outside that run are a crop, not a gap, and so is the past
// before the first shown group. One update replaces groups, slots, the inverse
// lookup and the gaps together. The slot of the anchored execution is kept, so
// a repair to the left of a detached pointer leaves the chart under it. When
// that execution is gone its nearest surviving neighbour stays in place, and
// without an anchor the oldest surviving group does.
#include "../../models/ChartInstrument.hpp"
#include "marketdata/ExecutionVolumeGroups.hpp"
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace chart {

class LiveVolumeMap {
public:
    using Group = sentinel::marketdata::VolumeGroup;
    using Hour = sentinel::marketdata::VolumeHour;
    static constexpr int64_t unit = instrument::unitsPerVolumeSlot; // positions per slot
    static constexpr size_t maxGroups = 32'768;    // held, the worker's delivered window
    static constexpr size_t maxHours = 4'096;      // held facts, with or without groups
    static constexpr size_t maxPositions = 32'768; // shown, separators included
    // Slots stay inside [minSlot, maxSlot): room both ways from the origin.
    static constexpr int64_t originSlot = int64_t{1} << 32;
    static constexpr int64_t minSlot = int64_t{1} << 31, maxSlot = int64_t{3} << 31;

    enum class Gap : uint8_t {
        Unverified, // fills seen, the hour's start is not proved
        Missing,    // an id is missing or disputed
        Closing,    // the hour ended and its last trades await a witness
        Withdrawn,  // trades out of order across the hour
    };
    // One hour of a publication. Keep the held groups in [firstIndex, fromIndex),
    // then append. The facts are replaced even when no price moves.
    struct Delta {
        Hour hour;
        bool removed = false;
        uint32_t firstIndex = 0, fromIndex = 0;
        std::span<const Group> groups;
    };
    struct Work {
        uint64_t written = 0; // groups stored
        uint64_t dropped = 0; // groups released
        uint64_t laid = 0;    // hours visited to place the slots
        uint64_t moved = 0;   // kept groups whose slot changed
        bool operator==(const Work&) const = default;
    };
    struct Outcome {
        bool applied = false; // false: refused, and the map is now empty
        int64_t dirtyFrom = 0, dirtyTo = 0; // slots that may differ, [from, to)
        bool anchorLost = false;            // the anchored execution is no longer shown
        std::optional<uint64_t> neighbour;  // first id of the surviving group that was held in place
        Work work;
    };
    // An anchor is a retained execution id. Without one, or when it was not
    // shown before, the oldest surviving group keeps its slot.
    Outcome apply(std::span<const Delta> hours, bool reset, std::optional<uint64_t> anchor = {});
    void clear();

    struct Entry {
        enum class Kind : uint8_t { Outside, Group, Gap };
        Kind kind = Kind::Outside;
        const Group* group = nullptr; // Group only
        Gap gap = Gap::Unverified;    // Gap only
    };
    Entry at(int64_t slot) const;
    // The slot holding a position, or nothing outside the checked range.
    static std::optional<int64_t> slotAt(double position);
    std::optional<int64_t> slotOf(uint64_t id) const; // the shown group holding this execution
    const Group* find(uint64_t id) const;
    const Group* nearest(uint64_t id) const; // a shown group, the one below first
    const Group* oldest() const;
    const Group* newest() const;
    std::optional<int64_t> pricedEnd() const; // one past the newest group's slot
    // The newest group while nothing later is known: no gap, unpriced trade or undelivered
    // group follows it. Its close is then the newest verified price.
    const Group* confirmedNewest() const;
    std::optional<Gap> gapIn(int64_t from, int64_t to) const; // first separator in [from, to)

    size_t positions() const { return total_ - hidden_; }
    size_t groups() const { return groups_; } // held, shown or not
    size_t hours() const { return hours_.size(); }
    size_t separators() const;
    int64_t firstSlot() const { return base_; }
    int64_t endSlot() const { return base_ + int64_t(positions()); }
    // Why nothing is shown before the first slot.
    enum class Past : uint8_t { None, Cropped, Unpriced };
    Past past() const { return past_; }

    // Shown groups with a slot in [from, to), oldest first.
    template <class F> void each(int64_t from, int64_t to, F&& visit) const {
        const int64_t lo = from < base_ ? base_ : from, hi = to < endSlot() ? to : endSlot();
        if (lo >= hi) return;
        const size_t begin = size_t(lo - base_) + hidden_, end = size_t(hi - base_) + hidden_;
        for (auto run = runAt(begin); run != runs_.end() && run->start < end; ++run) {
            const auto& held = run->hour->groups;
            const size_t first = begin > run->start ? begin - run->start : 0;
            for (size_t i = first; i < held.size() && run->start + i < end; ++i)
                visit(base_ + int64_t(run->start + i - hidden_), held[i]);
        }
    }

private:
    struct Held {
        Hour meta;
        uint32_t first = 0; // index of groups.front()
        std::deque<Group> groups;
        uint32_t end() const { return first + uint32_t(groups.size()); }
    };
    struct Run { // an hour with shown groups
        const Held* hour = nullptr;
        size_t start = 0; // offset of its first group among all positions
        bool gapBefore = false;
        Gap why = Gap::Unverified;
    };
    struct Mark {
        int64_t hourMs = 0;
        uint32_t first = 0, end = 0;
        size_t start = 0;
    };
    struct Before {
        std::vector<Mark> runs;
        int64_t base = 0;
        size_t hidden = 0, shown = 0;
        uint64_t firstId = 0, lastId = 0; // of everything shown
        uint64_t newestId = 0;            // first id of the newest group
        bool gapAtEnd = false;
        std::optional<int64_t> anchor;
    };
    using Runs = std::vector<Run>;

    bool accepts(std::span<const Delta> hours) const;
    bool accepts(const Delta& delta) const;
    void put(const Delta& delta, Work& work);
    struct Laying { // between the last shown group and the hour being placed
        bool gap = false, crop = false;
        Gap why = Gap::Unverified;
        void note(Gap reason) { // the first reason names a coalesced range
            if (!gap) why = reason;
            gap = true;
        }
    };
    bool layout(Work& work);
    bool place(const Held& held, Laying& at);
    void hideOldest();
    void remember(std::optional<uint64_t> anchor);
    bool align(std::span<const Delta> hours, std::optional<uint64_t> anchor, Outcome& out);
    void alignById();
    struct Kept {
        int64_t was = 0, shift = 0;
        uint64_t count = 0;
    };
    std::optional<Kept> keptIn(const Run& run, const Mark& mark, std::span<const Delta> hours) const;
    void gatherKept(std::span<const Delta> hours);
    void holdNeighbour(uint64_t anchor, Outcome& out);
    std::optional<size_t> offsetOf(uint64_t id) const; // among all positions, hidden ones too
    Runs::const_iterator runAt(size_t offset) const;   // the run holding it, or the next one
    Outcome refuse();

    std::map<int64_t, Held> hours_;
    Runs runs_;
    Before before_; // keeps its capacity between updates
    std::vector<Kept> kept_;
    size_t total_ = 0, hidden_ = 0, groups_ = 0;
    int64_t base_ = originSlot;
    bool tailGap_ = false;
    Gap tailWhy_ = Gap::Unverified;
    Past past_ = Past::None;
};

static_assert(LiveVolumeMap::maxPositions < 48'000);

} // namespace chart
