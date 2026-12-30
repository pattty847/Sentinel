#include "ExecutionRunStore.hpp"
#include <algorithm>
#include <limits>

namespace sentinel::marketdata {
namespace {
constexpr auto MaxId = std::numeric_limits<uint64_t>::max();

uint64_t endId(uint64_t first, uint64_t width) {
    return first + std::min(width - 1, MaxId - first);
}

auto lowerBound(auto& rows, uint64_t id) {
    return std::lower_bound(rows.begin(), rows.end(), id,
                            [](const auto& row, uint64_t value) { return row.fill.id < value; });
}

void observe(TickSlot& slot, const ExecutionFill& fill) {
    if (!slot.prices) {
        slot.prices = TickSlot::Prices{fill.id, fill.id, fill.exchangeMs,
                                       fill.price, fill.price, fill.price, fill.price};
    } else {
        auto& p = *slot.prices;
        p.lastId = fill.id;
        p.high = std::max(p.high, fill.price);
        p.low = std::min(p.low, fill.price);
        p.close = fill.price;
    }
    ++slot.observed;
    slot.volume += fill.size; // bounded by the enclosing block's checked sum
}

TickCoverage classify(const TickSlot& slot, const TickBounds& bounds, std::optional<uint64_t> latest) {
    if (slot.conflicts) return TickCoverage::Conflict;
    if (slot.observed == slot.expected) return TickCoverage::Complete;
    if (!slot.prices) {
        const auto first = slot.key * slot.expected;
        if ((bounds.loadingBefore && endId(first, slot.expected) < *bounds.loadingBefore) ||
            (bounds.loadingAfter && first > *bounds.loadingAfter))
            return TickCoverage::Loading;
        return TickCoverage::Unavailable;
    }

    const auto& p = *slot.prices;
    if (p.lastId - p.firstId + 1 != slot.observed) return TickCoverage::Incomplete;
    const bool liveTail = bounds.live && p.lastId == latest && p.lastId != MaxId;
    if (liveTail && slot.firstPresent) return TickCoverage::Forming;
    if (!slot.firstPresent && (!bounds.loadingBefore || p.firstId > *bounds.loadingBefore))
        return TickCoverage::Incomplete;
    if (!slot.lastPresent && !liveTail && (!bounds.loadingAfter || p.lastId < *bounds.loadingAfter))
        return TickCoverage::Incomplete;
    return TickCoverage::Loading;
}
} // namespace

void ExecutionRunStore::clear() {
    blocks_.clear();
    pinnedBlocks_.reset();
    retained_ = 0;
}

bool ExecutionRunStore::reset(Session session) {
    if (session_ && session <= *session_) return false;
    clear();
    session_ = session;
    active_ = true;
    return true;
}

bool ExecutionRunStore::invalidate(Session session) {
    if (!current(session)) return false;
    clear();
    active_ = false;
    return true;
}

bool ExecutionRunStore::pin(Session session, std::optional<IdRange> range) {
    if (!current(session)) return false;
    if (!range) {
        pinnedBlocks_.reset();
        return true;
    }
    const auto first = range->first / Width, last = range->last / Width;
    if (range->first > range->last || last - first + 1 >= MaxBlocks) return false;
    pinnedBlocks_ = IdRange{first, last};
    return true;
}

bool ExecutionRunStore::pinned(uint64_t block) const {
    return pinnedBlocks_ && pinnedBlocks_->first <= block && block <= pinnedBlocks_->last;
}

std::optional<uint64_t> ExecutionRunStore::latestId(Session session) const {
    if (!current(session) || blocks_.empty()) return {};
    return blocks_.rbegin()->second.rows.back().fill.id;
}

ExecutionRunStore::Update ExecutionRunStore::insert(Session session, const ExecutionFill& fill) {
    if (!current(session)) return {Result::Stale};
    if (fill.exchangeMs < 0 || fill.price <= 0 || fill.size <= 0 || fill.count != 1 ||
        (fill.side != flow::Side::Buy && fill.side != flow::Side::Sell))
        return {Result::Invalid};

    const auto key = fill.id / Width;
    auto it = blocks_.find(key);
    Update update{Result::Inserted};
    if (it == blocks_.end()) {
        if (blocks_.size() == MaxBlocks) {
            auto victim = blocks_.begin();
            // At least one block is unpinned. Skip the entire pinned interval.
            if (pinned(victim->first)) victim = blocks_.upper_bound(pinnedBlocks_->last);
            if (!pinned(key) && key < victim->first) return {Result::OutsideWindow};
            const auto first = victim->first * Width;
            update.evicted = IdRange{first, endId(first, Width)};
            retained_ -= victim->second.rows.size();
            blocks_.erase(victim);
        }
        it = blocks_.try_emplace(key).first;
    }

    auto& block = it->second;
    auto& rows = block.rows;
    auto pos = rows.empty() || rows.back().fill.id < fill.id ? rows.end() : lowerBound(rows, fill.id);
    if (pos != rows.end() && pos->fill.id == fill.id) {
        if (pos->conflict) return {Result::Quarantined};
        if (pos->fill == fill) return {Result::Duplicate};
        pos->conflict = true;
        block.volume -= pos->fill.size;
        return {Result::Conflict};
    }
    if (fill.size > std::numeric_limits<int64_t>::max() - block.volume) return {Result::Overflow};
    rows.insert(pos, Entry{fill});
    block.volume += fill.size;
    ++retained_;
    return update;
}

std::optional<TickSlot> ExecutionRunStore::slot(Session session, uint32_t ticks, uint64_t key,
                                                TickBounds bounds) const {
    if (!current(session) || (ticks != 10 && ticks != 100 && ticks != 1000) || key > MaxId / ticks ||
        (bounds.live && bounds.loadingAfter) ||
        (bounds.loadingBefore && bounds.loadingAfter && *bounds.loadingBefore > *bounds.loadingAfter))
        return {};

    TickSlot result;
    result.key = key;
    result.expected = ticks;
    const auto first = key * ticks, last = endId(first, ticks);
    // Each supported width divides Width exactly. Even the final, truncated
    // uint64 bucket fits in one block and can never be reported complete.
    if (const auto it = blocks_.find(first / Width); it != blocks_.end()) {
        const auto& rows = it->second.rows;
        for (auto row = lowerBound(rows, first); row != rows.end() && row->fill.id <= last; ++row) {
            if (row->conflict) ++result.conflicts;
            else observe(result, row->fill);
        }
        if (result.prices) {
            result.firstPresent = result.prices->firstId == first;
            result.lastPresent = result.prices->lastId - first == ticks - 1;
        }
    }
    result.coverage = classify(result, bounds, latestId(session));
    return result;
}

std::optional<ExecutionFill> ExecutionRunStore::find(Session session, uint64_t id) const {
    if (!current(session)) return {};
    const auto it = blocks_.find(id / Width);
    if (it == blocks_.end()) return {};
    const auto& rows = it->second.rows;
    const auto row = lowerBound(rows, id);
    if (row == rows.end() || row->fill.id != id || row->conflict) return {};
    return row->fill;
}

std::optional<std::vector<ExecutionRunStore::IdRange>>
ExecutionRunStore::gaps(Session session, IdRange range) const {
    if (!current(session) || range.first > range.last) return {};
    std::vector<IdRange> missing;
    auto next = range.first;
    for (auto it = blocks_.lower_bound(range.first / Width);
         it != blocks_.end() && it->first <= range.last / Width; ++it) {
        const auto& rows = it->second.rows;
        for (auto row = lowerBound(rows, next); row != rows.end() && row->fill.id <= range.last; ++row) {
            const auto id = row->fill.id;
            if (next < id) missing.push_back({next, id - 1});
            if (id == range.last) return missing;
            next = id + 1;
        }
    }
    missing.push_back({next, range.last});
    return missing;
}

} // namespace sentinel::marketdata
