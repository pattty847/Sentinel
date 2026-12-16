#pragma once
// Coinbase journals in tests. Real frames always carry sequence_num: one counter
// per connection on every channel, 0 after transport-up. Replay and the verifier
// reject anything else (marketdata/SequenceContinuity.hpp), so fixtures written
// without sequences go through this stamp. It fills in the next value only on a
// JSON-object frame that has no sequence_num; a fixture that sets one (gap,
// regression and start fixtures) passes unchanged and the count continues from it.
#include "capture/RawCapture.hpp"
#include <map>

namespace testsupport {
class SequenceStamp {
public:
    sentinel::capture::Record operator()(sentinel::capture::Record r) {
        using sentinel::capture::Kind;
        if (r.kind == Kind::TransportUp) next_[r.connection] = 0;
        if (r.kind != Kind::Frame) return r;
        auto j = nlohmann::json::parse(r.payload, nullptr, false);
        if (!j.is_object()) return r;
        auto& next = next_[r.connection];
        const auto it = j.find("sequence_num");
        if (it != j.end()) {
            if (it->is_number_unsigned()) next = it->get<uint64_t>() + 1;
            return r;
        }
        j["sequence_num"] = next++;
        r.payload = j.dump();
        return r;
    }
    // The value the next unsequenced frame of this connection would get.
    uint64_t peek(uint64_t connection) const {
        const auto it = next_.find(connection);
        return it == next_.end() ? 0 : it->second;
    }
private:
    std::map<uint64_t, uint64_t> next_;
};

// One product stream: a capture::Writer whose append() stamps sequences.
class SequencedWriter : public sentinel::capture::Writer {
public:
    using Writer::Writer;
    void append(const sentinel::capture::Record& r) { Writer::append(stamp_(r)); }
    // A copy that continues this stream without advancing it: for records a
    // test sends around the writer (fan-out packets that are never durable).
    SequenceStamp next() const { return stamp_; }
private:
    SequenceStamp stamp_;
};
} // namespace testsupport
