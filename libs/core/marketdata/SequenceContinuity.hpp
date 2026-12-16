#pragma once
// Coinbase sequence continuity: the one decision that live ingest, journal replay
// and the capture verifier share. Pure: no I/O, no clock, no Qt, no allocation.
// Each consumer keeps its own recovery action (reconnect, stop observation,
// fail the run); none of them may judge sequence numbers by itself.
//
// Rules (a stream is one product's view of one connection):
// 1. A direct (v1) sequence is an integer in [0, 2^53]. Absent or null is
//    Missing, another type is Malformed, outside the range is OutOfDomain.
// 2. connectionStart() forgets everything: no state survives a transport-up.
//    A direct stream's first integer frame is the connection's baseline:
//    a snapshot establishes it whatever its number (Accept at 0, otherwise
//    AcceptBaseline); any other first frame is AcceptBaseline with
//    unanchoredStart set and the book withheld until a snapshot continues it.
//    Every later frame on every channel is exactly previous + 1.
// 3. After boundary() (an entry with no known predecessor) the first integer is
//    AcceptBaseline. A boundary where the predecessor is still known (the next
//    hourly file of the same connection) is not a boundary: keep feeding frames,
//    or restore() an exported state.
// 4. A snapshot on a continuous sequence is accepted and clears needsSnapshot,
//    with or without a transport-up before it. Being a snapshot repairs nothing
//    by itself: a rejected integer re-anchors the predecessor, and only a later
//    snapshot that continues it (or a new connectionStart()) restores the book.
// 5. Routed (v2) product streams are historical (capture writes direct v1) and
//    keep journal replay's rules from before this validator, unchanged: an
//    absent sequence is accepted unchecked; a present one must be an integer in
//    [0, INT64_MAX) (null or another type is rejected) and greater than the
//    previous one, skipping forward over other products' frames freely; a
//    receipt is rejected only when it reports sequence gaps itself, and never
//    moves the predecessor. The capture verifier keeps its own routed checks.
// 6. Every Reject sets needsSnapshot and counts once under its reason. The
//    rejected frame itself delivers nothing (book or trades). Book data stays
//    withheld until a repairing snapshot (rule 4); a later trade frame that is
//    itself sequence-valid is delivered, because trades are events, not book
//    state. (This narrows the packet's "deliver nothing until rule 4 recovers".)
// A frame's decision reads only the predecessor and whether a connection start
// is pending; anchors() says which frames set the predecessor whatever came
// before (trade-only consumers start fresh on that, JournalFeed::tradeEntry).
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
        None, Missing, Malformed, OutOfDomain, Gap, Duplicate, Regression,
        ReceiptGap
    };
    static constexpr size_t ReasonCount = 8;
    static const char* name(Reason);

    // The envelope's sequence_num field as found.
    struct Field {
        enum class Type : uint8_t { Absent, Null, NotInteger, Integer };
        Type type = Type::Absent;
        bool negative = false;
        uint64_t value = 0; // magnitude when Integer
        static Field absent() { return {}; }
        static Field notInteger() { return {Type::NotInteger, false, 0}; }
        static Field integer(uint64_t v) { return {Type::Integer, false, v}; }
        static Field signedInteger(int64_t v);
        static Field null() { return {Type::Null, false, 0}; }
        // Reads envelope["sequence_num"] (the root key only).
        static Field of(const nlohmann::json& envelope);
    };
    enum class FrameKind : uint8_t { Snapshot, Other };
    // Snapshot when an l2_data envelope carries a snapshot event for product.
    static FrameKind kindOf(const nlohmann::json& envelope, const std::string& product);
    enum class Stream : uint8_t { Direct, Routed };
    struct Result {
        Decision decision = Decision::Accept;
        Reason reason = Reason::None;
        bool unanchoredStart = false; // a direct connection whose first frame is not a snapshot
        bool rejected() const { return decision == Decision::Reject; }
    };
    // Exported in replay anchors; restore() validates before installing.
    struct State {
        std::optional<uint64_t> predecessor;
        bool sawConnectionStart = false;     // first frame of an observed start is still undecided
        bool needsSnapshot = true;
        bool operator==(const State&) const = default;
    };
    // Whether a frame with this field leaves the predecessor at its value
    // whatever the state before it (accepted or rejected): an integer in the
    // stream's domain.
    static bool anchors(Field, Stream);

    void connectionStart();
    void boundary();
    void restore(const State&); // throws std::invalid_argument on an impossible state
    const State& state() const { return state_; }
    Result frame(Field, FrameKind, Stream);
    // A routed receipt's own sequence_gaps count (rule 5).
    Result receipt(uint64_t sequenceGaps);
    bool needsSnapshot() const { return state_.needsSnapshot; }
    uint64_t rejected(Reason r) const { return rejected_[static_cast<size_t>(r)]; }
    uint64_t rejectedTotal() const;
    uint64_t unanchoredStarts() const { return unanchoredStarts_; }

private:
    Result reject(Reason, std::optional<uint64_t> anchor);
    Result routed(Field, FrameKind);
    State state_;
    std::array<uint64_t, ReasonCount> rejected_{};
    uint64_t unanchoredStarts_ = 0;
};

} // namespace sentinel::marketdata
