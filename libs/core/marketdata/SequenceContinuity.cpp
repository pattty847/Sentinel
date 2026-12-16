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
    case Reason::Gap: return "gap";
    case Reason::Duplicate: return "duplicate";
    case Reason::Regression: return "regression";
    case Reason::ReceiptGap: return "receipt_gap";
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
    if (it == envelope.end()) return absent();
    if (it->is_null()) return null();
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

bool SequenceContinuity::anchors(Field f, Stream stream) {
    if (f.type != Field::Type::Integer || f.negative) return false;
    return stream == Stream::Direct ? f.value <= MaxSequence : f.value < uint64_t(INT64_MAX);
}

void SequenceContinuity::connectionStart() {
    state_ = State{};
    state_.sawConnectionStart = true;
}

void SequenceContinuity::boundary() {
    state_ = State{};
}

void SequenceContinuity::restore(const State& s) {
    // A routed predecessor may exceed 2^53 (rule 5); nothing reaches INT64_MAX.
    if ((s.predecessor && *s.predecessor >= uint64_t(INT64_MAX)) || (s.sawConnectionStart && s.predecessor))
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

SequenceContinuity::Result SequenceContinuity::routed(Field field, FrameKind kind) {
    auto& s = state_;
    if (field.type == Field::Type::Absent) {
        if (kind == FrameKind::Snapshot) s.needsSnapshot = false;
        return {};
    }
    if (field.type == Field::Type::Null) return reject(Reason::Missing, {});
    if (field.type == Field::Type::NotInteger) return reject(Reason::Malformed, {});
    if (!anchors(field, Stream::Routed)) return reject(Reason::OutOfDomain, {});
    const auto value = field.value;
    if (s.predecessor && value <= *s.predecessor)
        return reject(value == *s.predecessor ? Reason::Duplicate : Reason::Regression, value);
    if (kind == FrameKind::Snapshot) s.needsSnapshot = false;
    s.predecessor = value;
    s.sawConnectionStart = false;
    return {};
}

SequenceContinuity::Result SequenceContinuity::frame(Field field, FrameKind kind, Stream stream) {
    if (stream == Stream::Routed) return routed(field, kind);
    if (field.type == Field::Type::Absent || field.type == Field::Type::Null) return reject(Reason::Missing, {});
    if (field.type == Field::Type::NotInteger) return reject(Reason::Malformed, {});
    if (!anchors(field, Stream::Direct)) return reject(Reason::OutOfDomain, {});
    const auto value = field.value;
    auto& s = state_;
    Result result;
    if (!s.predecessor) {
        if (!s.sawConnectionStart) result.decision = Decision::AcceptBaseline;
        else if (kind != FrameKind::Snapshot) {
            result = {Decision::AcceptBaseline, Reason::None, true};
            ++unanchoredStarts_;
        } else if (value != 0) {
            result.decision = Decision::AcceptBaseline;
        }
    } else if (value != *s.predecessor + 1) {
        const auto previous = *s.predecessor;
        return reject(value == previous ? Reason::Duplicate : value < previous ? Reason::Regression : Reason::Gap, value);
    }
    if (kind == FrameKind::Snapshot) s.needsSnapshot = false;
    s.predecessor = value;
    s.sawConnectionStart = false;
    return result;
}

SequenceContinuity::Result SequenceContinuity::receipt(uint64_t sequenceGaps) {
    if (sequenceGaps != 0) return reject(Reason::ReceiptGap, {});
    return {};
}

} // namespace sentinel::marketdata
