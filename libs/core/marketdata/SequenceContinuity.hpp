#pragma once
// Coinbase sequence continuity: the one decision that live ingest, journal replay
// and the capture verifier share. Pure: no I/O, no clock, no Qt, no allocation.
// Each consumer keeps its own recovery action (reconnect, stop observation,
// fail the run); none of them may judge sequence numbers by itself.
//
// Rules (a stream is one product's view of one connection):
// 1. A sequence is an integer in [0, 2^53]. Absent or null is Missing, another
//    type is Malformed, outside the range is OutOfDomain.
// 2. After connectionStart() a direct (v1) stream's first frame carries 0 and
//    every later frame on every channel is exactly previous + 1.
// 3. After boundary() (an entry with no known predecessor) the first integer is
//    AcceptBaseline. A boundary where the predecessor is still known (the next
//    hourly file of the same connection) is not a boundary: keep feeding frames,
//    or restore() an exported state.
// 4. A snapshot on a continuous sequence is accepted and clears needsSnapshot,
//    with or without a transport-up before it. Being a snapshot repairs nothing
//    by itself: a rejected integer re-anchors the predecessor, and only a later
//    snapshot that continues it (or a new connectionStart()) restores the book.
// 5. Routed (v2) product streams skip forward over other products' frames. They
//    must only increase; receipts prove the skipped ranges: each starts at the
//    previous receipt's last + 1 (0 after connectionStart), its count matches its
//    range, it reports no gaps, and the frames it closes lie inside its range.
// 6. Every Reject sets needsSnapshot and counts once under its reason. The
//    rejected frame itself delivers nothing (book or trades). Book data stays
//    withheld until a repairing snapshot (rule 4); a later trade frame that is
//    itself sequence-valid is delivered, because trades are events, not book
//    state. (This narrows the packet's "deliver nothing until rule 4 recovers".)
// Receipt state (nextReceipt, batch) exists only on routed streams.
// Owner decision 2026-12-14: a direct connection whose first sequence is above 0
// is rejected (live reconnects); if the next connection with a frame also starts
// above 0, its first frame is AcceptBaseline with unanchoredStart set, so the
// verifier, replay and live all flag the same frame from the same journal.
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <nlohmann/json_fwd.hpp>

namespace sentinel::marketdata {

class SequenceContinuity {
public:
    static constexpr uint64_t MaxSequence = uint64_t{1} << 53;
    enum class Decision : uint8_t { Accept, AcceptBaseline, Reject };
    enum class Reason : uint8_t {
        None, Missing, Malformed, OutOfDomain, NonZeroStart, Gap, Duplicate, Regression,
        ReceiptGap, ReceiptMismatch
    };
    static constexpr size_t ReasonCount = 10;
    static const char* name(Reason);

    // The envelope's sequence_num field as found.
    struct Field {
        enum class Type : uint8_t { Absent, NotInteger, Integer };
        Type type = Type::Absent;
        bool negative = false;
        uint64_t value = 0; // magnitude when Integer
        static Field absent() { return {}; }
        static Field notInteger() { return {Type::NotInteger, false, 0}; }
        static Field integer(uint64_t v) { return {Type::Integer, false, v}; }
        static Field signedInteger(int64_t v);
        // Reads envelope["sequence_num"]; null counts as absent.
        static Field of(const nlohmann::json& envelope);
    };
    enum class FrameKind : uint8_t { Snapshot, Other };
    // Snapshot when an l2_data envelope carries a snapshot event for product.
    static FrameKind kindOf(const nlohmann::json& envelope, const std::string& product);
    enum class Stream : uint8_t { Direct, Routed };
    struct Receipt {
        uint64_t first = 0, last = 0, count = 0, gaps = 0;
        // Reads first_seq, last_seq, count and sequence_gaps. A receipt without
        // a readable range proves nothing: it comes back as a mismatch (last < first).
        static Receipt of(const nlohmann::json& receipt);
    };
    struct Result {
        Decision decision = Decision::Accept;
        Reason reason = Reason::None;
        bool unanchoredStart = false;
        // A direct connection start at 0: the state no longer depends on
        // anything before that connectionStart() (cold replay entry).
        bool zeroStart = false;
        bool rejected() const { return decision == Decision::Reject; }
    };
    // Exported in replay anchors; restore() validates before installing.
    struct State {
        std::optional<uint64_t> predecessor;
        bool sawConnectionStart = false;     // first frame of an observed start is still undecided
        bool needsSnapshot = true;
        bool startRejected = false;          // the last decided connection start was NonZeroStart
        std::optional<uint64_t> nextReceipt; // routed: first sequence the next receipt must cover
        std::optional<uint64_t> batchFirst, batchLast; // routed frames awaiting their receipt
        bool operator==(const State&) const = default;
    };

    void connectionStart();
    void boundary();
    void restore(const State&); // throws std::invalid_argument on an impossible state
    const State& state() const { return state_; }
    Result frame(Field, FrameKind, Stream);
    Result receipt(const Receipt&);
    bool needsSnapshot() const { return state_.needsSnapshot; }
    uint64_t rejected(Reason r) const { return rejected_[static_cast<size_t>(r)]; }
    uint64_t rejectedTotal() const;
    uint64_t unanchoredStarts() const { return unanchoredStarts_; }

private:
    Result reject(Reason, std::optional<uint64_t> anchor);
    State state_;
    std::array<uint64_t, ReasonCount> rejected_{};
    uint64_t unanchoredStarts_ = 0;
};

} // namespace sentinel::marketdata
