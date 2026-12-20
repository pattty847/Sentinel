#pragma once
#include <algorithm>
#include <cmath>

namespace tpo {

// Local logical pixels. Both distributions keep the calendar session's anchor.
// No dependence on camera origin, loaded neighbours or chart candle interval.
struct ProfileSplit {
    static constexpr double defaultShare = 2.0 / 3.0;
    static constexpr double innerPeriods = 2.5, outerPeriods = 4.0;
    double cells = 0, left = 0, right = 0, endGap = 0, previousGap = 0;
    bool operator==(const ProfileSplit&) const = default;

    static ProfileSplit layout(double width, double period, double share = defaultShare) {
        if (!(width > 0 && period > 0)) return {};
        // At 89 px across a compact session, reserve 33 for time, 8 between
        // profiles, 31 for volume and 17 before the next session. Let natural
        // period spacing take over as soon as the gaps are wider.
        const double scale = std::min(width / 89.0, 1.0);
        const double inner = std::max(innerPeriods * period, 8 * scale);
        const auto outerGap = [period](double span) {
            return std::min(span, std::max(outerPeriods * period, 17 * std::min(span / 89., 1.)));
        };
        const double outer = outerGap(width);
        const double right = width - outer;
        double left = width * std::clamp(share, 0., 1.);
        if (share == defaultShare && right > inner) {
            // Blend continuously into the wide split. Keep explicit shares exact.
            const double t = std::clamp((width - 96) / (336 - 96), 0., 1.);
            const double paired = inner + (right - inner) * (33.0 / 64.0);
            // Four periods can consume the entire last third of a trading
            // session. Keep short sessions balanced so neither shape shrinks
            // as zoom increases. Full days have at least 46 half-hours.
            const double longSession = std::clamp((width / period - 20) / 16, 0., 1.);
            left = std::lerp(paired, left, t * t * (3 - 2 * t) * longSession);
        }
        // A preceding session can be shorter (5.5–11 h across DST).
        // Bound its trailing gap without consulting visible neighbours.
        return {std::max(0., left - inner), std::min(left, right), right, outer, outerGap(width / 2)};
    }

    double cellWidth(double period, int longest) const {
        return std::min(period, cells / std::max(1, longest));
    }

    struct Ink {
        double left, right, side, ib, leftRoom;
        bool operator==(const Ink&) const = default;
    };
    Ink ink(double cellWidth, double dpr, bool snap) const {
        const auto edge = [=](double v) { return snap ? std::round(v * dpr) / dpr : v; };
        const double pixel = 1 / dpr;
        const double frame = std::max(pixel, 1.);
        const double outer = std::floor(endGap * dpr) * pixel;
        const double l = edge(left), r = edge(right);
        // A slot narrower than a physical pixel cannot hold a facing bar.
        const bool drawable = (right - left) * dpr >= 1 && (r - l) * dpr >= 1 - 1e-9;
        const double side = drawable && l - std::ceil(cells * dpr) * pixel >= frame + pixel &&
                            outer >= frame + pixel ? frame : 0;
        // The session anchors snap independently. Allow a pixel for alignment
        // and the previous POC stroke before placing left-side decorations.
        const double leftRoom = std::max(0., std::floor(previousGap * dpr) * pixel - pixel - frame);
        const double room = leftRoom - 2 * pixel; // clear pixel and IB offset
        const double ib = room >= pixel ? std::min(std::clamp(cellWidth * .25, 2., 4.), room) : 0.;
        return {drawable ? l : r, r, side, ib, leftRoom};
    }
};

} // namespace tpo
