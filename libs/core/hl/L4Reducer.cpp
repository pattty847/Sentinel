#include "L4Reducer.hpp"
#include <cmath>
#include <stdexcept>
#include <unordered_set>

namespace sentinel::hl {
namespace {
constexpr int64_t DecimalMax = 999'999'999'999'999'999;
constexpr uint8_t Removal = 1, Upsert = 31;

double price(int64_t p) { return static_cast<double>(p) / 10.0; }
bool validPrice(int64_t p) {
    return p > 0 && p <= DecimalMax && std::llround(price(p) * 10.0) == p;
}
Key key(int64_t p, int64_t q) { return {q > 0 ? 1 : -1, p}; }

void updateCounts(Counts& c, const Order& old, const Row& r) {
    ++c.updates;
    c.price += old.price != r.price;
    c.side += (old.size > 0) != (r.size > 0);
    c.owner += old.owner != r.owner;
    c.time += old.ts != r.ts;
    auto a = std::abs(old.size), b = std::abs(r.size);
    if (b < a) ++c.reduced;
    else if (b == a) ++c.same;
    else ++c.grew;
}
} // namespace

std::vector<recording::Level> toLevels(const Levels& batch) {
    std::vector<recording::Level> out;
    out.reserve(batch.size());
    for (const auto& [k, q] : batch) {
        if (!validPrice(k.second) || q < 0 || (k.first != -1 && k.first != 1))
            throw std::invalid_argument("invalid HL level");
        out.push_back({k.first > 0, price(k.second), static_cast<double>(q) / 100'000.0});
    }
    return out;
}

void L4Reducer::drop(Result& result) {
    result.dropped |= usable_;
    usable_ = false;
    orders_.clear();
    levels_.clear();
}

bool L4Reducer::plan(const Frame& f, Levels& batch) const {
    // Subtract all departures first. Each old order is unique, so every intermediate
    // is nonnegative and bounded by either the initial or final total.
    std::unordered_set<uint64_t> seen;
    seen.reserve(f.rows.size());
    auto total = [&](Key k) -> int64_t& {
        auto [it, fresh] = batch.try_emplace(k, 0);
        if (fresh && !f.snapshot) {
            auto old = levels_.find(k);
            if (old != levels_.end()) it->second = old->second;
        }
        return it->second;
    };
    for (const auto& r : f.rows) {
        if (r.mask == Removal) {
            if (f.snapshot) return false;
        } else if (r.mask != Upsert || !validPrice(r.price) || !r.size ||
                   r.size < -DecimalMax || r.size > DecimalMax) return false;
        if (!seen.insert(r.id).second) return false;
        if (!f.snapshot) {
            auto it = orders_.find(r.id);
            if (it != orders_.end()) {
                const auto& old = it->second;
                total(key(old.price, old.size)) -= std::abs(old.size);
            }
        }
    }
    for (const auto& r : f.rows) {
        if (r.mask == Removal) continue;
        auto& q = total(key(r.price, r.size));
        if (q > INT64_MAX - std::abs(r.size)) return false;
        q += std::abs(r.size);
    }
    return true;
}

void L4Reducer::commit(const Frame& f, const Levels& batch, Counts& c) {
    if (f.snapshot) {
        orders_.clear();
        levels_.clear();
        c.snapshotRows += f.rows.size();
    }
    auto high = high_;
    for (const auto& r : f.rows) {
        if (r.mask == Removal) {
            if (orders_.erase(r.id)) ++c.known;
            else ++c.unknown;
            continue;
        }
        if (!f.snapshot) {
            auto it = orders_.find(r.id);
            if (it == orders_.end()) {
                ++c.added;
                if (high_ && r.id <= *high_) ++c.low;
            } else updateCounts(c, it->second, r);
        }
        orders_[r.id] = {r.price, r.size, r.owner, r.ts};
        if (!high || r.id > *high) high = r.id;
    }
    high_ = high;
    for (const auto& [k, total] : batch) {
        if (total) levels_[k] = total;
        else levels_.erase(k);
    }
    usable_ = true;
}

Result L4Reducer::apply(const Unit& u) {
    Result out;
    for (const auto& g : u.gaps)
        if (g.channel == "order_book") drop(out);
    if (u.tag >= Tag::Missing || (u.tag == Tag::End && u.status != FileStatus::Clean)) drop(out);
    if (u.tag == Tag::Cutover) high_.reset();
    if (u.tag != Tag::Frame) {
        if (u.tag == Tag::Rejected) ++ignored_;
        return out;
    }
    const auto& f = u.frame;
    if (f.channel != "order_book" || !f.anchored || (!f.snapshot && !usable_)) {
        ++ignored_;
        return out;
    }
    auto& counts = counters_[{f.channel, f.epoch, f.recvNs / 3'600'000'000'000ULL}];
    if (!plan(f, out.batch)) {
        ++counts.invalid;
        drop(out);
        out.batch.clear();
        out.change = Result::Change::Invalid;
        return out;
    }
    commit(f, out.batch, counts);
    out.change = f.snapshot ? Result::Change::Snapshot : Result::Change::Update;
    return out;
}
} // namespace sentinel::hl
