#include "ProfileTpoScene.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>

namespace profile_render {
namespace p = sentinel::profile;
namespace {
int decimals(double tick) {
    int d = 0;
    while (d < 8 && std::abs(tick * std::pow(10.0, d) - std::round(tick * std::pow(10.0, d))) > 1e-6) ++d;
    return d;
}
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
    return number(value, *suffix ? 1 : 2) + suffix;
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

std::vector<std::pair<std::string, std::string>> statsLines(const ProfileResult& result, Measure measure) {
    if (!result.profile) return {};
    const auto& d = result.profile->data();
    const double tick = double(d.grid.profileTick) / d.grid.priceScale;
    const int places = decimals(tick);
    std::vector<std::pair<std::string, std::string>> out;
    const auto& extremes = result.time.extremes;
    out.push_back({"Range", extremes ? number(double(extremes->highRow - extremes->lowRow + 1) * tick, places) : "-"});
    out.push_back({"Volume", compact(double(result.volume.total) / d.grid.baseScale)});
    const auto& va = (measure == Measure::Time ? result.time : result.volume).valueArea;
    out.push_back({"VA width", va ? number(double(va->highRow - va->lowRow + 1) * tick, places) : "-"});
    const int rotation = result.periods ? rotationFactor(*result.periods) : 0;
    out.push_back({"Rotation", (rotation > 0 ? "+" : "") + std::to_string(rotation)});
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
    const auto& stats = measure == Measure::Time ? result.time : result.volume;
    if (stats.valueArea) {
        tpo::FixedLevels levels;
        levels.pocAbs = stats.valueArea->poc;
        levels.vaLowAbs = stats.valueArea->lowRow;
        levels.vaHighAbs = stats.valueArea->highRow;
        if (const auto& ib = result.time.initialBalance) {
            levels.ib.present = true; levels.ib.lowAbs = ib->lowRow; levels.ib.highAbs = ib->highRow;
        }
        out->levels = levels;
    }
    if (d.extent) {
        out->volumeLowAbs = d.extent->lowRow;
        out->buy.assign(d.buy.begin(), d.buy.end());
        out->sell.assign(d.sell.begin(), d.sell.end());
    }
    out->stats = statsLines(result, measure);
    size_t occupied = 0;
    for (const auto& rows : out->rowsByPeriod) occupied += rows.size();
    sLog_Probe("profile.tpo", "session=" << out->startMs << " engine=" << (result.periods ? result.periods->size() : 0)
               << " periods=" << count << " occupied=" << occupied << " top=" << topAbs
               << " poc=" << (out->levels ? out->levels->pocAbs : -1));
    return out;
}

bool TpoScene::update(const ProfileSnapshotPtr& snapshot, double drawnStartMs, double drawnEndMs,
                      Measure measure, int64_t periodMs) {
    std::vector<const ProfileResult*> visible;
    double tick = 0;
    int64_t low = INT64_MAX, high = INT64_MIN;
    if (snapshot) {
        for (const auto& r : snapshot->profiles) {
            if (!r.profile) continue;
            const auto& d = r.profile->data();
            if (double(d.spec.t1) <= drawnStartMs || double(d.spec.t0) >= drawnEndMs) continue;
            visible.push_back(&r);
            tick = double(d.grid.profileTick) / d.grid.priceScale;
            if (d.extent) { low = std::min(low, d.extent->lowRow); high = std::max(high, d.extent->highRow); }
        }
    }
    // The top row stays put until the data leaves it, so retained sessions keep their geometry.
    if (tick != scene_.tick || (high >= low && (high >= scene_.topAbs || scene_.topAbs - low > (1 << 22)))) {
        cache_.clear();
        scene_.tick = tick;
        scene_.topAbs = high >= low ? (high / 512 + 2) * 512 : 0;
    }
    std::vector<std::shared_ptr<const TpoOverlayRenderer::SessionInput>> sessions;
    std::map<Key, std::shared_ptr<const TpoOverlayRenderer::SessionInput>> kept;
    for (const auto* r : visible) {
        const Key key{r->profile.get(), measure, periodMs};
        auto found = cache_.find(key);
        auto input = found != cache_.end() ? found->second
                                           : tpoSession(*r, measure, periodMs, scene_.topAbs, ++version_);
        kept[key] = input;
        sessions.push_back(std::move(input));
    }
    cache_.swap(kept);
    if (sessions == scene_.sessions) return false;
    scene_.sessions = std::move(sessions);
    return true;
}
} // namespace profile_render
