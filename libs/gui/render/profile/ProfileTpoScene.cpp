#include "ProfileTpoScene.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>

namespace profile_render {
namespace p = sentinel::profile;
namespace {
std::string number(double value, int places) {
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.*f", places, value);
    return buffer;
}
std::string compact(double value) {
    const char* suffix = "";
    for (const char* s : {"K", "M", "B"}) {
        if (std::abs(value) < 1000.0) break;
        value /= 1000.0; suffix = s;
    }
    // Under one base unit (a quiet session of a high-priced coin) keep four decimals.
    return number(value, *suffix ? 1 : std::abs(value) < 1.0 ? 4 : 2) + suffix;
}
int sign(int64_t a, int64_t b) { return a > b ? 1 : a < b ? -1 : 0; }
}

int rotationFactor(const std::vector<ProfilePeriod>& periods) {
    int out = 0;
    const p::RowRange* previous = nullptr;
    p::RowRange current;
    p::RowRange last;
    for (const auto& period : periods) {
        if (period.rows.empty()) continue;
        current = {period.rows.front().lowRow, period.rows.back().highRow};
        if (previous) out += sign(current.highRow, last.highRow) + sign(current.lowRow, last.lowRow);
        last = current; previous = &last;
    }
    return out;
}

TpoOverlayRenderer::Title profileTitle(const ProfileResult& result, size_t tpoCount) {
    TpoOverlayRenderer::Title out{result.title, {}};
    if (!result.profile) return out;
    const auto& d = result.profile->data();
    const double scale = double(d.grid.baseScale);
    int64_t buy = 0, sell = 0;
    for (const auto v : d.buy) buy += v;
    for (const auto v : d.sell) sell += v;
    const int64_t delta = buy - sell;
    const int rotation = result.periods ? rotationFactor(*result.periods) : 0;
    out.lines.push_back({"TPO", std::to_string(tpoCount)});
    out.lines.push_back({"V", compact(double(result.volume.total) / scale)});
    out.lines.push_back({"D", (delta > 0 ? "+" : "") + compact(double(delta) / scale), sign(delta, 0)});
    out.lines.push_back({"R/F", (rotation > 0 ? "+" : "") + std::to_string(rotation)});
    return out;
}

std::shared_ptr<TpoOverlayRenderer::SessionInput> tpoSession(const ProfileResult& result, Measure measure,
                                                              int64_t periodMs, int64_t topAbs, uint64_t version) {
    auto out = std::make_shared<TpoOverlayRenderer::SessionInput>();
    const auto& d = result.profile->data();
    const auto engineLen = d.spec.periodLen;
    if (periodMs < engineLen || periodMs % engineLen) periodMs = engineLen;
    out->startMs = d.spec.t0; out->endMs = d.spec.t1; out->periodMs = periodMs; out->version = version;
    const auto count = size_t((d.spec.t1 - d.spec.t0 + periodMs - 1) / periodMs);
    out->rowsByPeriod.resize(count);
    if (result.periods) {
        std::vector<std::optional<p::RowRange>> span(count);
        for (const auto& period : *result.periods) {
            if (period.rows.empty() || period.startMs < d.spec.t0) continue;
            const auto index = size_t((period.startMs - d.spec.t0) / periodMs);
            if (index >= count) continue;
            auto& rows = out->rowsByPeriod[index];
            if (periodMs == engineLen) {
                for (const auto& run : period.rows)
                    for (auto row = run.lowRow; row <= run.highRow; ++row) rows.push_back(int(topAbs - row - 1));
            } else {
                auto& s = span[index];
                const p::RowRange r{period.rows.front().lowRow, period.rows.back().highRow};
                s = s ? p::RowRange{std::min(s->lowRow, r.lowRow), std::max(s->highRow, r.highRow)} : r;
            }
        }
        for (size_t i = 0; i < count; ++i)
            if (span[i]) for (auto row = span[i]->lowRow; row <= span[i]->highRow; ++row)
                out->rowsByPeriod[i].push_back(int(topAbs - row - 1));
    }
    // The engine's levels always replace the display model's own, even when this measure has
    // no value area: then none is drawn (never the model's Time-derived one).
    const auto& stats = measure == Measure::Time ? result.time : result.volume;
    tpo::FixedLevels levels;
    levels.hasValueArea = bool(stats.valueArea);
    if (stats.valueArea) {
        levels.pocAbs = stats.valueArea->poc;
        levels.vaLowAbs = stats.valueArea->lowRow;
        levels.vaHighAbs = stats.valueArea->highRow;
    }
    if (const auto& ib = result.time.initialBalance) {
        levels.ib.present = true; levels.ib.lowAbs = ib->lowRow; levels.ib.highAbs = ib->highRow;
    }
    out->levels = levels;
    if (d.extent) {
        out->volumeLowAbs = d.extent->lowRow;
        out->buy.assign(d.buy.begin(), d.buy.end());
        out->sell.assign(d.sell.begin(), d.sell.end());
    }
    size_t occupied = 0;
    for (const auto& rows : out->rowsByPeriod) occupied += rows.size();
    out->title = profileTitle(result, occupied);
    sLog_Probe("profile.tpo", "session=" << out->startMs << " engine=" << (result.periods ? result.periods->size() : 0)
               << " periods=" << count << " occupied=" << occupied << " top=" << topAbs
               << " poc=" << (out->levels ? out->levels->pocAbs : -1));
    return out;
}

bool TpoScene::update(const ProfileSnapshotPtr& snapshot, double drawnStartMs, double drawnEndMs,
                      Measure measure, int64_t periodMs) {
    size_t first = 0, last = 0;
    if (snapshot) {
        const auto& profiles = snapshot->profiles;
        const auto begin = std::lower_bound(profiles.begin(), profiles.end(), drawnStartMs,
            [](const ProfileResult& r, double t) { return !r.profile || double(r.profile->data().spec.t1) <= t; });
        first = size_t(begin - profiles.begin());
        last = first;
        while (last < profiles.size() && profiles[last].profile &&
               double(profiles[last].profile->data().spec.t0) < drawnEndMs) ++last;
    }
    if (snapshot == snapshot_ && first == first_ && last == last_ && measure == measure_ && periodMs == periodMs_)
        return false;
    snapshot_ = snapshot; first_ = first; last_ = last; measure_ = measure; periodMs_ = periodMs;
    ++reconciles_;
    double tick = scene_.tick;
    int64_t low = INT64_MAX, high = INT64_MIN;
    for (size_t i = first; i < last; ++i) {
        const auto& d = snapshot->profiles[i].profile->data();
        tick = double(d.grid.profileTick) / d.grid.priceScale;
        if (d.extent) { low = std::min(low, d.extent->lowRow); high = std::max(high, d.extent->highRow); }
    }
    // The top row stays put until the data leaves it, so retained sessions keep their geometry.
    if (tick != scene_.tick || (high >= low && (high >= scene_.topAbs || scene_.topAbs - low > (1 << 22)))) {
        cache_.clear();
        scene_.tick = tick;
        scene_.topAbs = high >= low ? (high / 512 + 2) * 512 : 0;
    }
    next_.clear();
    for (size_t i = first; i < last; ++i) {
        const auto& r = snapshot->profiles[i];
        const auto found = std::find_if(cache_.begin(), cache_.end(), [&](const Cached& c) {
            return c.source == r.profile && c.measure == measure && c.periodMs == periodMs &&
                   c.input->title.name == r.title;
        });
        next_.push_back(found != cache_.end() ? std::move(*found)
            : Cached{r.profile, measure, periodMs, tpoSession(r, measure, periodMs, scene_.topAbs, ++version_)});
    }
    cache_.swap(next_);
    bool changed = scene_.sessions.size() != cache_.size();
    scene_.sessions.resize(cache_.size());
    for (size_t i = 0; i < cache_.size(); ++i) {
        changed |= scene_.sessions[i] != cache_[i].input;
        scene_.sessions[i] = cache_[i].input;
    }
    return changed;
}
} // namespace profile_render
