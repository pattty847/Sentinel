#pragma once
#include "L4Reducer.hpp"

namespace sentinel::hl {
inline const std::string Product = "HL-BTC";

inline recording::RecorderConfig recorderConfig(const std::filesystem::path& root) {
    recording::RecorderConfig cfg;
    cfg.root = root;
    cfg.priceScale = 10;
    cfg.sizeScale = {1e-5, 819};
    cfg.layers = {{"near", 10, .95, 1.05, false, {}}, {"deep", 50, .25, 4., false, {}}};
    cfg.latenessMs = 2'000;
    return cfg;
}

struct TimeCounts {
    uint64_t notTimeOk{}, staleStart{};
};

// One producer, one recording::BookRecorder (or a forwarding test spy).
// Without delivery the reducer's usability distinguishes suspended from no table.
// The last delivered clocks survive loss of the table, even across a cutover.
template<class Recorder>
class Delivery {
public:
    explicit Delivery(Recorder& recorder) : recorder_(recorder) {}
    const L4Reducer& reducer() const { return reducer_; }
    const auto& timeCounters() const { return timeCounters_; }

    void apply(const Unit& unit) {
        const auto result = reducer_.apply(unit);
        // A gap can precede a replacement snapshot in the very same unit.
        if (result.dropped) suspend();
        const auto& f = unit.frame;
        if (unit.tag != Tag::Frame || f.channel != "order_book") return;

        // Compare against receive-derived bounds to avoid subtracting an
        // arbitrary signed venue timestamp. Only recorder clocks truncate to ms.
        const auto local = static_cast<int64_t>(f.recvNs / 1'000'000);
        const bool timeOk = f.clockValid && f.frameMs <= local + 5'000 &&
                            (!anchor_ || f.frameMs >= anchor_->venue);
        if (!timeOk) ++counts(f).notTimeOk;
        if (result.change == Result::Change::Ignored || result.change == Result::Change::Invalid) return;
        if (!timeOk) {
            suspend();
            return;
        }
        const auto earliestStart = local - 10'000 + (f.recvNs % 1'000'000 != 0);
        if (!delivering_ && f.frameMs < earliestStart) {
            ++counts(f).staleStart;
            return;
        }

        if (!delivering_ || f.snapshot)
            recorder_.onSnapshotAt(Product, f.frameMs, local, toLevels(reducer_.levels()));
        else
            recorder_.onUpdatesAt(Product, f.frameMs, local, toLevels(result.batch));
        anchor_ = Anchor{f.frameMs, local};
        delivering_ = true;
    }

private:
    TimeCounts& counts(const Frame& f) {
        return timeCounters_[{f.channel, f.epoch, f.recvNs / 3'600'000'000'000ULL}];
    }

    void suspend() {
        if (!delivering_) return;
        recorder_.onInvalid(Product, anchor_->local, "HL discontinuity");
        delivering_ = false;
    }

    struct Anchor { int64_t venue, local; };
    Recorder& recorder_;
    L4Reducer reducer_;
    std::map<Bucket, TimeCounts> timeCounters_;
    std::optional<Anchor> anchor_;
    bool delivering_ = false;
};
} // namespace sentinel::hl
