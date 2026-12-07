#pragma once
#include "chart/feeds/CvdFeed.hpp"

namespace chart {
// One mailbox consumer shared by the curve and footer. Neither pane depends on
// the other's visibility, node lifetime or sync order. Only sync touches current.
class CvdState {
public:
    CvdPresentation& presentation() { return presentation_; }
    const CvdPresentation& presentation() const { return presentation_; }
    CvdMailbox& mailbox() { return mailbox_; }
    const CvdSnapshot& current() const { return *current_; }
    uint64_t revision() const { return revision_; }
    void sync() { if (mailbox_.take(current_)) ++revision_; }
private:
    CvdPresentation presentation_;
    CvdMailbox mailbox_{&presentation_};
    std::unique_ptr<CvdSnapshot> current_ = std::make_unique<CvdSnapshot>();
    uint64_t revision_ = 0;
};
} // namespace chart
