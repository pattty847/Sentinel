#pragma once
#include "chart/core/PaneLayout.hpp"
#include <array>
#include <string_view>

namespace chart {
// The stored order includes hidden indicators. A move exchanges two visible
// neighbours, leaving an off indicator in its own slot for when it returns.
class PaneArrangement {
public:
    static constexpr std::array<uint64_t, 3> kDefault{PaneLayout::kVolume, PaneLayout::kCvd, PaneLayout::kRsi};

    explicit PaneArrangement(std::string_view order = {}) {
        if (order.empty()) return;
        std::sort(ids_.begin(), ids_.end(), [order](auto a, auto b) {
            return order.find(name(a)) < order.find(name(b));
        });
        if (encoded() != order) ids_ = kDefault;
    }
    std::string encoded() const {
        return std::string(name(ids_[0])) + ',' + name(ids_[1]) + ',' + name(ids_[2]);
    }
    std::optional<PaneArrangement> moved(const PaneLayout& layout, uint64_t id, int direction) const {
        if ((direction != -1 && direction != 1) || !shown(layout, id)) return {};
        auto next = *this;
        const auto from = std::find(next.ids_.begin(), next.ids_.end(), id);
        if (from == next.ids_.end()) return {};
        int index = int(from - next.ids_.begin()) + direction;
        while (index >= 0 && index < int(ids_.size())) {
            if (shown(layout, ids_[size_t(index)])) {
                std::swap(*from, next.ids_[size_t(index)]);
                return next;
            }
            index += direction;
        }
        return {};
    }
    // Price publishes the time mapping, so it must retain a usable viewport
    // during inspection. The enlarged size never becomes a preferred height.
    bool apply(PaneLayout& layout, double height, uint64_t maximized = 0) const {
        const double space = height - PaneLayout::kPriceMinimum - layout.divider();
        if (space >= 24 && std::find(ids_.begin(), ids_.end(), maximized) != ids_.end() && shown(layout, maximized)) {
            return layout.setPanes({{PaneLayout::kPrice, 0, PaneLayout::kPriceMinimum, true, true},
                                    {maximized, space, 24, false, false}});
        }
        size_t index = shown(layout, PaneLayout::kFooter) ? 2 : 1;
        for (const auto id : ids_) {
            if (!shown(layout, id)) continue;
            if (index < layout.panes().size() && layout.panes()[index].id != id) layout.move(id, index);
            ++index;
        }
        return false;
    }
private:
    static bool shown(const PaneLayout& layout, uint64_t id) {
        return std::any_of(layout.panes().begin(), layout.panes().end(), [id](const auto& pane) { return pane.id == id; });
    }
    static const char* name(uint64_t id) {
        return id == PaneLayout::kVolume ? "volume" : id == PaneLayout::kCvd ? "cvd" : "rsi";
    }
    std::array<uint64_t, 3> ids_ = kDefault;
};
} // namespace chart
