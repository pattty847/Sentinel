#pragma once
// The byte gate's anchor check (scripts/dev/roll-byte-compare.py), with
// production code only. A roll resumed from each anchor of a continuous roll
// must continue it exactly: AnchorStore decodes the sidecar (envelope, lengths,
// CRC), roll() restores it (feed, book, recorder) and replays to the next
// quarter boundary, whose anchor must be byte-identical to the continuous one,
// and every minute it commits must equal the continuous minute. By induction
// over the quarters, a resume from any anchor reproduces the continuous output.
// The last quarter rolls to the day end. Journals are only read.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sentinel::roller::gate {
struct AnchorCheck {
    std::string anchor;  // YYYY-MM-DD/HHMM.anchor
    std::string problem; // empty: the resume continues the continuous roll exactly
    uint64_t rows = 0;   // minutes compared
};
std::vector<AnchorCheck> checkAnchors(const std::filesystem::path& journal, const std::filesystem::path& continuous,
                                      const std::filesystem::path& scratch, const std::string& product, int64_t dayMs);
// Negative checks for the gate itself: a corrupt envelope, and a well-formed
// anchor whose validator state says the last connection start was rejected.
void flipLastByte(const std::filesystem::path& anchor);
void setStartRejected(const std::filesystem::path& anchor, bool value);
} // namespace sentinel::roller::gate
