#include "SequenceContinuity.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>

namespace sentinel::marketdata {

const char* SequenceContinuity::name(Reason r) {
    switch (r) {
    case Reason::None: return "none";
    case Reason::Missing: return "missing";
    case Reason::Malformed: return "malformed";
    case Reason::OutOfDomain: return "out_of_domain";
    case Reason::NonZeroStart: return "nonzero_start";
    case Reason::Gap: return "gap";
    case Reason::Duplicate: return "duplicate";
    case Reason::Regression: return "regression";
    case Reason::ReceiptGap: return "receipt_gap";
    case Reason::ReceiptMismatch: return "receipt_mismatch";
    }
    return "unknown";
}

SequenceContinuity::Field SequenceContinuity::Field::signedInteger(int64_t v) {
    if (v < 0) return {Type::Integer, true, uint64_t(0) - static_cast<uint64_t>(v)};
    return integer(static_cast<uint64_t>(v));
}

SequenceContinuity::Field SequenceContinuity::Field::of(const nlohmann::json& envelope) {
    if (!envelope.is_object()) return notInteger();
    const auto it = envelope.find("sequence_num");
    if (it == envelope.end() || it->is_null()) return absent();
    if (it->is_number_unsigned()) return integer(it->get<uint64_t>());
    if (it->is_number_integer()) return signedInteger(it->get<int64_t>());
    return notInteger();
}

namespace {
bool textIs(const nlohmann::json& object, const char* key, std::string_view expected) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() && it->get_ref<const std::string&>() == expected;
}
}

SequenceContinuity::FrameKind SequenceContinuity::kindOf(const nlohmann::json& envelope, const std::string& product) {
    if (!envelope.is_object() || !textIs(envelope, "channel", "l2_data")) return FrameKind::Other;
    const auto events = envelope.find("events");
    if (events == envelope.end() || !events->is_array()) return FrameKind::Other;
    for (const auto& e : *events)
        if (e.is_object() && textIs(e, "product_id", product) && textIs(e, "type", "snapshot"))
            return FrameKind::Snapshot;
    return FrameKind::Other;
}

SequenceContinuity::Receipt SequenceContinuity::Receipt::of(const nlohmann::json& j) {
    const auto field = [&](const char* key) -> std::optional<uint64_t> {
        if (!j.is_object()) return {};
        const auto it = j.find(key);
        if (it == j.end() || !it->is_number_unsigned()) return {};
        return it->get<uint64_t>();
    };
    const auto first = field("first_seq"), last = field("last_seq"), count = field("count"), gaps = field("sequence_gaps");
    if (!first || !last || !count || !gaps) return {1, 0, 0, 0};
    return {*first, *last, *count, *gaps};
}

void SequenceContinuity::connectionStart() {
    const bool startRejected = state_.startRejected;
    state_ = State{};
    state_.sawConnectionStart = true;
    state_.startRejected = startRejected; // survives an empty connection
}

void SequenceContinuity::boundary() {
    state_ = State{};
}

void SequenceContinuity::restore(const State& s) {
    const bool batch = s.batchFirst.has_value();
    if ((s.predecessor && *s.predecessor > MaxSequence) ||
        (s.nextReceipt && *s.nextReceipt > MaxSequence + 1) ||
        batch != s.batchLast.has_value() ||
        (batch && (*s.batchFirst > *s.batchLast || *s.batchLast > MaxSequence || !s.predecessor)) ||
        (s.sawConnectionStart && s.predecessor))
        throw std::invalid_argument("invalid sequence continuity state");
    state_ = s;
}

uint64_t SequenceContinuity::rejectedTotal() const {
    uint64_t total = 0;
    for (const auto n : rejected_) total += n;
    return total;
}

SequenceContinuity::Result SequenceContinuity::reject(Reason reason, std::optional<uint64_t> anchor) {
    // Re-anchor on the rejected value (when it is one) so that frames which
    // continue it are accepted; only a later snapshot restores the book.
    if (anchor) {
        state_.predecessor = anchor;
        state_.sawConnectionStart = false;
    }
    state_.needsSnapshot = true;
    ++rejected_[static_cast<size_t>(reason)];
    return {Decision::Reject, reason, false};
}

SequenceContinuity::Result SequenceContinuity::frame(Field field, FrameKind kind, Stream stream) {
    if (field.type == Field::Type::Absent) return reject(Reason::Missing, {});
    if (field.type == Field::Type::NotInteger) return reject(Reason::Malformed, {});
    if (field.negative || field.value > MaxSequence) return reject(Reason::OutOfDomain, {});
    const auto value = field.value;
    auto& s = state_;
    Result result;
    if (!s.predecessor) {
        if (!s.sawConnectionStart) result.decision = Decision::AcceptBaseline;
        else if (stream == Stream::Direct) {
            if (value != 0 && !s.startRejected) {
                s.startRejected = true;
                return reject(Reason::NonZeroStart, value);
            }
            if (value != 0) {
                result = {Decision::AcceptBaseline, Reason::None, true};
                ++unanchoredStarts_;
            } else {
                result.zeroStart = true;
            }
            s.startRejected = false;
        }
        // A routed stream's first frame after a start is proved by its receipt.
    } else if (stream == Stream::Direct) {
        const auto previous = *s.predecessor;
        if (value != previous + 1)
            return reject(value == previous ? Reason::Duplicate : value < previous ? Reason::Regression : Reason::Gap, value);
    } else {
        const auto previous = *s.predecessor;
        if (value <= previous) return reject(value == previous ? Reason::Duplicate : Reason::Regression, value);
    }
    if (kind == FrameKind::Snapshot) s.needsSnapshot = false;
    if (stream == Stream::Routed) {
        // Receipt state exists only on routed streams: after a start the first
        // receipt must begin at 0. The batch keeps its extrema, so a rejected
        // regression inside it cannot hide a frame outside the receipt.
        if (s.sawConnectionStart) s.nextReceipt = 0;
        s.batchFirst = std::min(s.batchFirst.value_or(value), value);
        s.batchLast = std::max(s.batchLast.value_or(value), value);
    }
    s.predecessor = value;
    s.sawConnectionStart = false;
    return result;
}

SequenceContinuity::Result SequenceContinuity::receipt(const Receipt& r) {
    auto& s = state_;
    Reason reason = Reason::None;
    const auto expected = s.nextReceipt ? s.nextReceipt : s.sawConnectionStart ? std::optional<uint64_t>(0) : std::nullopt;
    if (r.gaps != 0 || (expected && r.first != *expected)) reason = Reason::ReceiptGap;
    else if (r.last < r.first || r.last > MaxSequence || r.count != r.last - r.first + 1 ||
             (s.batchFirst && (*s.batchFirst < r.first || *s.batchLast > r.last)))
        reason = Reason::ReceiptMismatch;
    s.batchFirst.reset(); s.batchLast.reset();
    if (r.last >= r.first && r.last <= MaxSequence) {
        s.nextReceipt = r.last + 1;
        if (!s.predecessor || *s.predecessor < r.last) {
            s.predecessor = r.last;
            s.sawConnectionStart = false;
        }
    } else {
        s.nextReceipt.reset();
    }
    if (reason != Reason::None) return reject(reason, {});
    return {};
}

} // namespace sentinel::marketdata
