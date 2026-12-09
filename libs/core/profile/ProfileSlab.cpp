#include "ProfileSlab.hpp"
#include "ProfileInternal.hpp"
#include "flow/FlowRowStep.hpp"
#include <map>

namespace sentinel::profile {
StraddlingBin::StraddlingBin(int64_t minute, int64_t row, int64_t tick)
    : std::invalid_argument("source bin straddles profile bins: minute=" + std::to_string(minute) +
                            " row=" + std::to_string(row) + " tick=" + std::to_string(tick)),
      minuteStart(minute), sourceRow(row), sourceTick(tick) {}

namespace {
struct Volumes { int64_t buy = 0, sell = 0; };
using Rows = std::map<int64_t, Volumes>;

std::optional<RowRange> ingest(const flow::FlowBar& bar, const Grid& grid, Rows& rows,
                               int64_t& unlocated, std::optional<PriceRange>& prices) {
    if (bar.timeframeMs != MinuteMs || bar.priceScale != grid.priceScale || bar.baseScale != grid.baseScale)
        throw std::invalid_argument("incompatible profile minute units or timeframe");
    const auto tick = flow::chunks::tickUnits(bar.nativeTick, bar.priceScale);
    if (bar.baseVolume < 0 || bar.buyVol < 0 || bar.sellVol < 0 ||
        bar.buyVol > bar.baseVolume || bar.sellVol > bar.baseVolume - bar.buyVol)
        throw std::invalid_argument("invalid profile minute volume");
    if (bar.count == 0) {
        if (!bar.rows.empty() || bar.baseVolume != 0)
            throw std::invalid_argument("nonempty profile minute without trades");
        return {};
    }
    const auto low = recording::priceUnits(bar.low, double(bar.priceScale));
    const auto high = recording::priceUnits(bar.high, double(bar.priceScale));
    if (!low || !high || *low > *high || bar.rows.empty() || bar.rows.front().offset != 0 ||
        bar.lowRow != recording::floorDiv(*low, tick) ||
        detail::add(bar.lowRow, bar.rows.back().offset) != recording::floorDiv(*high, tick))
        throw std::invalid_argument("profile minute needs complete rows and valid extrema");

    int last = -1;
    int64_t buy = 0, sell = 0;
    for (const auto& row : bar.rows) {
        if (row.offset <= last || row.offset > flow::chunks::MaxOffset || row.askVol < 0 || row.bidVol < 0)
            throw std::invalid_argument("invalid profile source row");
        last = row.offset;
        const auto sourceRow = detail::add(bar.lowRow, row.offset);
        const auto lo = detail::multiply(sourceRow, tick);
        const auto hi = detail::add(lo, tick - 1); // Last integer unit of the half-open source bin.
        const auto target = recording::floorDiv(lo, grid.profileTick);
        if (target != recording::floorDiv(hi, grid.profileTick))
            throw StraddlingBin(bar.startMs, sourceRow, tick);
        auto& to = rows[target];
        to.buy = detail::add(to.buy, row.askVol);
        to.sell = detail::add(to.sell, row.bidVol);
        buy = detail::add(buy, row.askVol);
        sell = detail::add(sell, row.bidVol);
    }
    if (buy != bar.buyVol || sell != bar.sellVol)
        throw std::invalid_argument("profile row volumes disagree with minute totals");
    unlocated = detail::add(unlocated, bar.baseVolume - buy - sell);
    prices = PriceRange{*low, *high};
    return RowRange{recording::floorDiv(*low, grid.profileTick), recording::floorDiv(*high, grid.profileTick)};
}

void cover(Coverage& coverage, const MinuteInput& minute) {
    switch (minute.state) {
    case MinuteState::Complete: ++coverage.complete; break;
    case MinuteState::Partial: ++coverage.partial; break;
    case MinuteState::Live: ++coverage.live; break;
    case MinuteState::Unrecorded:
        if (minute.bar) throw std::invalid_argument("unrecorded minute contains a bar");
        ++coverage.unrecorded;
        break;
    default: throw std::invalid_argument("invalid profile minute coverage");
    }
}
} // namespace

Slab buildSlab(const SlabKey& key, std::span<const MinuteInput> minutes, uint64_t revision) {
    detail::validateGrid(key.grid);
    detail::validateSpec({key.periodStart, detail::add(key.periodStart, key.periodLen), key.periodLen});
    if (uint64_t(key.periodLen / MinuteMs) != minutes.size())
        throw std::invalid_argument("profile slab needs explicit coverage for every minute");
    SlabData out;
    out.key = key;
    out.revision = revision;
    out.minuteExtremes.reserve(minutes.size());
    out.minuteStates.reserve(minutes.size());
    out.minutePrices.reserve(minutes.size());
    Rows rows;
    int64_t start = key.periodStart, totalVolume = 0;
    for (const auto& minute : minutes) {
        if (minute.startMs != start || (minute.bar && minute.bar->startMs != start))
            throw std::invalid_argument("unordered or misaligned profile minute");
        cover(out.coverage, minute);
        out.minuteStates.push_back(minute.state);
        std::optional<RowRange> extent;
        std::optional<PriceRange> prices;
        if (minute.bar) {
            extent = ingest(*minute.bar, key.grid, rows, out.unlocatedVolume, prices);
            totalVolume = detail::add(totalVolume, minute.bar->baseVolume);
        }
        out.minuteExtremes.push_back(extent);
        out.minutePrices.push_back(prices);
        if (prices) out.priceExtent = out.priceExtent
            ? PriceRange{std::min(out.priceExtent->low, prices->low), std::max(out.priceExtent->high, prices->high)} : *prices;
        detail::include(out.extent, extent);
        start = detail::add(start, MinuteMs);
    }
    const auto count = detail::rows(out.extent);
    out.occupied.assign(count, true);
    out.buy.assign(count, 0);
    out.sell.assign(count, 0);
    for (const auto& [row, volume] : rows) {
        const auto index = static_cast<size_t>(row - out.extent->lowRow);
        out.buy[index] = volume.buy;
        out.sell[index] = volume.sell;
    }
    return Slab(std::move(out));
}
} // namespace sentinel::profile
