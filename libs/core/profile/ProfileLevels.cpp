#include "ProfileLevels.hpp"
#include <algorithm>

namespace sentinel::profile {
LevelRun revisit(int64_t row, int64_t fromMs, std::span<const TimelinePeriod> timeline) {
    LevelRun out{row, fromMs, fromMs, LevelEnd::Open};
    int64_t cursor = fromMs;          // the next minute to examine
    std::optional<int64_t> pending;   // first of the trailing minutes with no data yet
    // Unknown data ends the line where knowledge ends: at the first not-yet-seen minute when
    // live minutes without data turn out to lie before later data (an unloaded stretch).
    const auto unresolved = [&](int64_t at) {
        out.toMs = pending ? *pending : at;
        out.end = LevelEnd::Unresolved;
        return out;
    };
    for (const auto& period : timeline) {
        const auto end = period.startMs + period.lengthMs;
        if (end <= cursor) continue;
        if (period.startMs > cursor || !period.slab) return unresolved(cursor);
        const auto& d = period.slab->data();
        if (!pending && d.coverage.isComplete() && (!d.extent || row < d.extent->lowRow || row > d.extent->highRow)) {
            cursor = end;
            continue;
        }
        const auto minutes = std::min(d.minuteStates.size(), d.minuteExtremes.size());
        for (auto i = size_t((cursor - period.startMs) / MinuteMs); i < minutes; ++i) {
            const auto t = period.startMs + int64_t(i) * MinuteMs;
            const auto& range = d.minuteExtremes[i];
            const auto state = d.minuteStates[i];
            if (range && range->lowRow <= row && row <= range->highRow) {
                if (pending) return unresolved(t);
                out.toMs = t;
                out.end = LevelEnd::Touched;
                return out;
            }
            // A partially recorded minute with recorded trades counts by its recorded range: on
            // recorded BTC days whole hours are Partial (a capture gap of seconds marks the
            // hour), and calling every one of them unknown ends nearly every line within a day.
            if (state == MinuteState::Unrecorded || (state == MinuteState::Partial && !range)) return unresolved(t);
            if (state == MinuteState::Live && !range) {
                if (!pending) pending = t;
                continue;
            }
            if (pending) return unresolved(t);
        }
        cursor = end;
    }
    out.toMs = pending ? *pending : cursor;
    return out;
}

NakedLevels nakedLevels(const Statistics& stats, int64_t fromMs, std::span<const TimelinePeriod> timeline) {
    if (!stats.valueArea) return {};
    const auto& va = *stats.valueArea;
    return {revisit(va.poc, fromMs, timeline), revisit(va.highRow, fromMs, timeline),
            revisit(va.lowRow, fromMs, timeline)};
}
} // namespace sentinel::profile
