#pragma once

#include "chart/core/FlowFooter.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace chart {
struct PaneSpec {
    uint64_t id = 0;
    double height = 0, minimum = 0;
    bool flexible = false, resizable = true;
    bool operator==(const PaneSpec&) const = default;
};
struct PaneExtent {
    uint64_t id;
    double top, height;
};
struct DividerHit {
    double top = 0, height = 0;
};

// Logical pixels, independent of any surface toolkit. If the host is smaller than
// the sum of the minimums, it must clip/scroll the layout; minimums never collapse.
// Only the flexible pane consumes spare space. Stored heights survive a small host.
class PaneLayout {
public:
    static constexpr uint64_t kPrice = 1, kCvd = 2, kFooter = 3, kVolume = 4, kRsi = 5;
    static constexpr double kPriceMinimum = 80;
    static constexpr double kFooterHeight = 55;
    static constexpr double kIndicatorMaximum = 400;
    static constexpr double kFooterCellsHeight = 72;
    static_assert(kFooterHeight == FlowFooterLayout::height && kFooterCellsHeight == FlowFooterLayout::cellsHeight);
    explicit PaneLayout(double divider = 1) : divider_(divider) {}
    const auto& panes() const { return panes_; }
    double divider() const { return divider_; }
    bool setPanes(std::vector<PaneSpec> panes) {
        if (!valid(panes, divider_)) return false;
        panes_ = std::move(panes);
        return true;
    }
    // Derive the displayed composition from preferred heights on each host resize.
    // Price gets first claim. Remove the footer before compressing indicators.
    static PaneLayout flowLayout(double height, double cvd, bool footer, double volume, double rsi = 0,
                                 double footerHeight = kFooterHeight) {
        const double priceMin = std::min(kPriceMinimum, std::max(0.0, height));
        cvd = std::isfinite(cvd) ? std::max(0.0, cvd) : 0.0;
        volume = std::isfinite(volume) ? std::max(0.0, volume) : 0.0;
        rsi = std::isfinite(rsi) ? std::max(0.0, rsi) : 0.0;
        const double dividers = (cvd > 0) + (volume > 0) + (rsi > 0);
        footer = footer && height >= priceMin + (cvd + dividers) + volume + footerHeight + 1 + rsi;
        const double space = std::max(0.0, height - priceMin - (footer ? footerHeight + 1 : 0) - dividers);
        PaneLayout layout;
        std::vector<PaneSpec> panes{{kPrice, 0, priceMin, true, true}};
        if (footer) panes.push_back({kFooter, footerHeight, footerHeight, false, false});
        // Below the combined minimum, share even the last few pixels. With a
        // single indicator, clamp it directly to preserve fractional heights.
        const double minima = std::min(volume, 24.) + std::min(cvd, 24.) + std::min(rsi, 24.);
        auto indicator = [&](uint64_t id, double preferred) {
            if (preferred <= 0 || space <= 0) return;
            double minimum = std::min(preferred, 24.);
            if (dividers == 1) preferred = std::min(preferred, space);
            else if (space < minima) preferred = space * minimum / minima;
            panes.push_back({id, preferred, std::min(preferred, minimum), false, true});
        };
        indicator(kVolume, volume);
        indicator(kCvd, cvd);
        indicator(kRsi, rsi);
        layout.setPanes(std::move(panes));
        return layout;
    }
    static std::vector<PaneExtent> flowPanes(double height, double cvd, bool footer, double volume = 0, double rsi = 0) {
        return flowLayout(height, cvd, footer, volume, rsi).layout(height);
    }
    std::vector<PaneExtent> layout(double height) const {
        std::vector<PaneExtent> out;
        if (panes_.empty()) return out;
        out.reserve(panes_.size());
        double available = std::max(0.0, height) - divider_ * (panes_.size() - 1);
        double fixed = 0, minima = 0, priceMin = 0;
        for (const auto& p : panes_) {
            if (p.flexible) priceMin = p.minimum;
            else { fixed += std::max(p.height, p.minimum); minima += p.minimum; }
        }
        const double spare = std::max(0.0, available - priceMin - minima);
        const double ratio = fixed > minima ? std::min(1.0, spare / (fixed - minima)) : 0;
        double top = 0;
        for (const auto& p : panes_) {
            const double h = p.flexible ? std::max(priceMin, available - fixed) :
                p.minimum + (std::max(p.height, p.minimum) - p.minimum) * ratio;
            out.push_back({p.id, top, h});
            top += h + divider_;
        }
        return out;
    }
    bool move(uint64_t id, size_t index) {
        const auto it = std::find_if(panes_.begin(), panes_.end(), [=](const auto& p) { return p.id == id; });
        if (it == panes_.end() || index >= panes_.size()) return false;
        const auto pane = *it;
        panes_.erase(it);
        panes_.insert(panes_.begin() + index, pane);
        return true;
    }
    bool remove(uint64_t id) {
        auto next = panes_;
        std::erase_if(next, [=](const auto& p) { return p.id == id; });
        return next.size() != panes_.size() && setPanes(std::move(next));
    }
    bool add(PaneSpec pane, size_t index) {
        if (index > panes_.size()) return false;
        auto next = panes_;
        next.insert(next.begin() + index, pane);
        return setPanes(std::move(next));
    }
    // Handles keep their original centre: the gap above Volume or the first
    // row of CVD/RSI, regardless of the visible rule thickness.
    // Give each three extra pixels per side, sharing a tiny pane at the
    // midpoint between rules. The time axis and other panes are off limits.
    DividerHit dividerHit(size_t index, const std::vector<PaneExtent>& extents) const {
        if (!resizeAbove(index) || extents.size() != panes_.size() || divider_ == 0) return {};
        const auto line = [&](size_t i) {
            const auto& below = extents[i + 1];
            return below.id == kCvd || below.id == kRsi ? below.top : below.top - divider_;
        };
        const auto middle = [&](size_t i) {
            const auto& shared = extents[i + 1];
            return std::clamp((line(i) + divider_ + line(i + 1)) * .5, shared.top, shared.top + shared.height);
        };
        const auto& below = extents[index + 1];
        double top = std::max(extents[index].top, line(index) - 3);
        double end = std::min(below.top + below.height, line(index) + divider_ + 3);
        if (index && resizeAbove(index - 1)) top = std::max(top, middle(index - 1));
        if (resizeAbove(index + 1)) end = std::min(end, middle(index));
        return {top, std::max(0., end - top)};
    }
    std::optional<size_t> dividerAt(double y, double height) const {
        const auto extents = layout(height);
        for (size_t i = 0; i + 1 < extents.size(); ++i) {
            const auto hit = dividerHit(i, extents);
            if (y >= hit.top && y < hit.top + hit.height) return i;
        }
        return {};
    }
    double resizeDivider(size_t index, double delta, double height) {
        const auto upper = resizeAbove(index);
        if (!upper || !std::isfinite(delta)) return 0;
        auto& above = panes_[*upper];
        auto& below = panes_[index + 1];
        const auto extents = layout(height);
        const double up = std::min(extents[*upper].height - above.minimum,
                                   growthLimit(below, extents[index + 1]));
        const double down = std::min(extents[index + 1].height - below.minimum,
                                     growthLimit(above, extents[*upper]));
        const double applied = std::clamp(delta, -up, down);
        if (applied == 0) return 0;
        // A drag commits the displayed layout. Keeping compressed neighbours'
        // larger preferences would redistribute space again and move other panes.
        for (size_t i = 0; i < panes_.size(); ++i)
            if (!panes_[i].flexible) panes_[i].height = extents[i].height;
        if (!above.flexible) above.height = extents[*upper].height + applied;
        if (!below.flexible) below.height = extents[index + 1].height - applied;
        return applied;
    }
    std::string serialize() const {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::setprecision(17) << 1 << ' ' << divider_ << ' ' << panes_.size();
        for (const auto& p : panes_)
            out << ' ' << p.id << ' ' << p.height << ' ' << p.minimum << ' ' << p.flexible << ' ' << p.resizable;
        return out.str();
    }
    static std::optional<PaneLayout> deserialize(const std::string& text) {
        std::istringstream in(text);
        in.imbue(std::locale::classic());
        int version;
        double divider;
        size_t count;
        if (!(in >> version >> divider >> count) || version != 1 || count == 0 || count > 128) return {};
        std::vector<PaneSpec> panes(count);
        for (auto& p : panes)
            if (!(in >> p.id >> p.height >> p.minimum >> p.flexible >> p.resizable)) return {};
        in >> std::ws;
        PaneLayout result(divider);
        if (!in.eof() || !result.setPanes(std::move(panes))) return {};
        return result;
    }
private:
    static double growthLimit(const PaneSpec& pane, const PaneExtent& extent) {
        if (pane.flexible || (pane.id != kVolume && pane.id != kCvd && pane.id != kRsi)) return std::numeric_limits<double>::infinity();
        return std::max(0., kIndicatorMaximum - extent.height);
    }
    std::optional<size_t> resizeAbove(size_t index) const {
        if (index >= panes_.size() || index + 1 >= panes_.size() || !panes_[index + 1].resizable) return {};
        if (panes_[index].resizable) return index;
        // The fixed footer follows the price pane when its lower edge moves.
        if (index == 1 && panes_[index].id == kFooter && panes_[0].id == kPrice &&
            panes_[0].flexible && panes_[0].resizable) return 0;
        return {};
    }
    static bool valid(const std::vector<PaneSpec>& panes, double divider) {
        if (!std::isfinite(divider) || divider < 0 || panes.empty()) return false;
        int flexible = 0;
        for (size_t i = 0; i < panes.size(); ++i) {
            const auto& p = panes[i];
            if (!p.id || !std::isfinite(p.height) || !std::isfinite(p.minimum) || p.height < 0 || p.minimum < 0) return false;
            flexible += p.flexible;
            for (size_t j = 0; j < i; ++j) if (panes[j].id == p.id) return false;
        }
        return flexible == 1;
    }
    double divider_;
    std::vector<PaneSpec> panes_;
};

// A gesture edits a temporary layout. Consume each pointer delta even at a
// limit so that the first step in the opposite direction moves the divider.
struct PaneResize {
    size_t index;
    double lastY;
    double movement = 0;
    bool move(PaneLayout& layout, double y, double height) {
        if (!std::isfinite(y)) return false;
        const auto applied = layout.resizeDivider(index, y - lastY, height);
        lastY = y;
        movement += applied;
        return applied != 0;
    }
    struct Heights { int volume = 0, cvd = 0, rsi = 0; };
    Heights result(const PaneLayout& layout) const {
        if (std::abs(movement) < .5) return {};
        // Round cumulative edges in display order. Rounding in a fixed
        // indicator order can move a divider by a pixel after a reorder.
        Heights result;
        double total = 0;
        int previous = 0;
        for (const auto& pane : layout.panes()) {
            if (pane.id != PaneLayout::kVolume && pane.id != PaneLayout::kCvd && pane.id != PaneLayout::kRsi) continue;
            total += pane.height;
            const int edge = int(std::round(total));
            if (pane.id == PaneLayout::kVolume) result.volume = edge - previous;
            else if (pane.id == PaneLayout::kCvd) result.cvd = edge - previous;
            else result.rsi = edge - previous;
            previous = edge;
        }
        return result;
    }
};
} // namespace chart
