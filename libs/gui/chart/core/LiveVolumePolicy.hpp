#pragma once
// What a detached 1 BTC view holds on to, what it asks the worker to keep and
// what the one chart notice may say. Pure arithmetic on LiveVolumeMap: no
// camera, no feed. Positions are slot * LiveVolumeMap::unit.
#include "LiveTickPolicy.hpp"
#include "LiveVolumeMap.hpp"

namespace chart::live_volume {
using Map = LiveVolumeMap;
using Range = live_ticks::Range; // inclusive execution ids

// A real execution and where its group sits in the view. The id is the first
// one of the group: a repair can change the group, never the execution.
struct Anchor {
    uint64_t id = 0;
    int64_t slot = 0;
    double fraction = 0; // of the view's width, at the left edge of the slot
    bool operator==(const Anchor&) const = default;
};
// The group under the pointer, else the group nearest the middle of the view.
// Nothing when the view [start, end) shows no group.
std::optional<Anchor> anchor(const Map& map, double start, double end, std::optional<double> pointer);
// The start of a view of `span` positions that shows `slot` where the anchor was.
int64_t startFor(const Anchor& anchor, int64_t slot, int64_t span);

// The ids a detached view asks the worker to keep: the shown groups around
// the anchor up to the nearest separator, within maxBlocks aligned id blocks.
// A separator hides an unknown number of groups, so a pin never spans one. A
// group wider than the limit is pinned by the part around its first id.
Range pin(const Map& map, double start, double end, const Anchor& anchor);

enum class Issue : uint8_t { None, Loading, Unverified, Missing, Closing, Withdrawn, Unavailable };
// A separator inside the view, or a detached view that lies wholly before the
// first shown group. Padding, a forming group and groups off screen are no issue.
Issue visible(const Map& map, double start, double end, bool detached);

// Satoshis as BTC with the digits that matter: "1.00", "2.40", "0.99999999".
// Integer arithmetic only, so 1.00000001 never reads as 1.00.
int formatBtc(int64_t satoshis, char (&out)[24]);
} // namespace chart::live_volume
