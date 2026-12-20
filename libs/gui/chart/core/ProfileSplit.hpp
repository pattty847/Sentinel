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
    double periodFraction = 0, requestedShare = defaultShare;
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
        return {std::max(0., left - inner), std::min(left, right), right, outer, outerGap(width / 2),
                period / width, share};
    }

    double cellWidth(double period, int longest) const {
        return std::min(period, cells / std::max(1, longest));
    }

    struct Ink {
        double left, right, side, ib, leftRoom, titleRight;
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
        return {drawable ? l : r, r, side, ib, leftRoom, r};
    }

    enum class Placement { SessionEnd, BesideTpo };

    // Cap the facing bars in pane space, independent of how much of this
    // session is on screen. Titles and levels retain their calendar bounds.
    Ink boundedInk(double cellWidth, int longest, double dpr, bool snap,
                   double paneWidth, Placement placement) const {
        auto result = ink(cellWidth, dpr, snap);
        const double sessionWidth = right + endGap;
        if (sessionWidth <= paneWidth) return result;
        // Freeze the limit at the split that just fits this pane. Some
        // compact profiles already use more than a third at that scale.
        // A limit based on the zoomed split would shrink those bars.
        const auto fit = layout(paneWidth, paneWidth * periodFraction, requestedShare);
        const double third = std::max(0., paneWidth / 3);
        const double limit = std::max(third, fit.right - fit.left);
        const auto atFit = fit.ink(0, dpr, snap);
        const double cap = snap ? std::max(std::floor(third * dpr) / dpr, atFit.right - atFit.left) : limit;
        if (result.right - result.left <= cap + 1e-9) return result;
        const double width = cap * dpr >= 1 - 1e-9 ? cap : 0;
        result.left = result.right - width;
        if (width == 0) result.side = 0;
        if (placement == Placement::BesideTpo && width > 0) {
            // Ease out of the ordinary split until the natural bar is twice
            // the cap. Keep the gap after the longest occupied row.
            const double t = std::clamp((right - left) / limit - 1., 0., 1.);
            const double beside = std::min(cells, longest * cellWidth) + (left - cells);
            const double x = std::lerp(result.left, beside, t * t * (3 - 2 * t));
            result.left = std::min(result.left, snap ? std::round(x * dpr) / dpr : x);
            result.right = result.left + width;
        }
        return result;
    }
};

} // namespace tpo
