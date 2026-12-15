#pragma once
// The byte gate's anchor check (scripts/dev/roll-byte-compare.py), with
// production code only. A roll resumed from each anchor of a continuous roll
// must continue it exactly: AnchorStore decodes the sidecar (envelope, lengths,
// CRC), roll() must restore it (feed, book, recorder), and the resume runs to the
// anchor after next. Then the next anchor must be byte-identical, every minute
// the resume committed must equal the continuous minute, and every continuous
// minute of the anchor's quarter must be among them (both directions, expected
// rows read from the continuous roll; from the recorder's saved committed
// watermark or first pending minute when that is before the anchor, so a
// carried minute counts). A resume that reaches the journal's end
// must cover every continuous minute from its anchor on and reach the
// continuous roll's committed watermark (both rolls hold the product writer
// lease, so checkpoints follow the recorder watermark). Journals are only read.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace sentinel::roller::gate {
struct AnchorCheck {
    std::string anchor;  // YYYY-MM-DD/HHMM.anchor
    std::string problem; // empty: the resume continues the continuous roll exactly
    uint64_t rows = 0;   // minutes compared
};
// Test seam: returning true ends the resume from `anchorMs` before that record.
using StopResume = std::function<bool(int64_t anchorMs, int64_t receiveMs)>;
std::vector<AnchorCheck> checkAnchors(const std::filesystem::path& journal, const std::filesystem::path& continuous,
                                      const std::filesystem::path& scratch, const std::string& product, int64_t dayMs,
                                      const StopResume& stopForTest = {});
// Negative checks for the gate itself: a corrupt envelope, a well-formed
// anchor whose validator predecessor is off by `delta`, and one whose recorder
// lost only its pending (carried) minutes.
void flipLastByte(const std::filesystem::path& anchor);
void dropPendingMinutes(const std::filesystem::path& anchor);
void shiftPredecessor(const std::filesystem::path& anchor, int64_t delta);
} // namespace sentinel::roller::gate
