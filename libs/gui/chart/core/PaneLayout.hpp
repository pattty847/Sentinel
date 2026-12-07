#pragma once

#include "chart/core/FlowFooter.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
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

// Logical pixels, independent of any surface toolkit. If the host is smaller than
// the sum of the minimums, it must clip/scroll the layout; minimums never collapse.
// Only the flexible pane consumes spare space. Stored heights survive a small host.
class PaneLayout {
public:
    static constexpr double kPriceMinimum = 80;
    static constexpr double kFooterHeight = 55;
    static_assert(kFooterHeight == FlowFooterLayout::height);
    explicit PaneLayout(double divider = 1) : divider_(divider) {}
    const auto& panes() const { return panes_; }
    double divider() const { return divider_; }
    bool setPanes(std::vector<PaneSpec> panes) {
        if (!valid(panes, divider_)) return false;
        panes_ = std::move(panes);
        return true;
    }
    // Fixed flow composition: remove the footer before shrinking CVD. A short
    // chart gives price its minimum first, or the whole host when even that cannot fit.
    static std::vector<PaneExtent> flowPanes(double height, double cvd, bool footer) {
        const double priceMin = std::min(kPriceMinimum, std::max(0.0, height));
        constexpr double footerHeight = kFooterHeight;
        cvd = std::max(0.0, cvd);
        const double cvdSpace = cvd > 0 ? cvd + 1 : 0;
        footer = footer && height >= priceMin + cvdSpace + footerHeight + 1;
        const double remaining = std::max(0.0, height - priceMin - (footer ? footerHeight + 1 : 0));
        cvd = std::min(cvd, std::max(0.0, remaining - 1));
        PaneLayout layout;
        std::vector<PaneSpec> panes{{1, 0, priceMin, true, true}};
        if (footer) panes.push_back({3, footerHeight, footerHeight, false, false});
        if (cvd > 0) panes.push_back({2, cvd, std::min(cvd, 24.0), false, true});
        layout.setPanes(std::move(panes));
        return layout.layout(height);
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
    double resizeDivider(size_t index, double delta, double height) {
        if (index + 1 >= panes_.size() || !std::isfinite(delta)) return 0;
        auto& above = panes_[index];
        auto& below = panes_[index + 1];
        if (!above.resizable || !below.resizable) return 0;
        const auto extents = layout(height);
        const double applied = std::clamp(delta, above.minimum - extents[index].height,
                                          extents[index + 1].height - below.minimum);
        if (applied == 0) return 0;
        // A drag commits the displayed layout. Keeping compressed neighbours'
        // larger preferences would redistribute space again and move other panes.
        for (size_t i = 0; i < panes_.size(); ++i)
            if (!panes_[i].flexible) panes_[i].height = extents[i].height;
        if (!above.flexible) above.height = extents[index].height + applied;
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
} // namespace chart
