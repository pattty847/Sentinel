#pragma once
// Ephemeral HL order_book pipe v1. Little endian, packed. Text = u16 byte length + UTF-8.
// Message = u32 following length (1..128 MiB), u8 kind, body. In order:
// 1 hello: u16 version, text canonical decoder JSON, 32 raw SHA256 bytes of input list.
// 2 unit: u8 gap count, gaps, u8 observation tag, observation. Zero-based positions
//   are three u64 (list index, observation index, decompressed offset).
//   Gap: text channel, text cause, u8 mask, [position after, u64 recvNs, i64 frameMs] bit 0,
//        position revealedAt, [u64 skippedAtObservation] bit 1.
//   1 start, 5 missing, 6 refused, 7 cutover: u64 list index.
//   2 end file: u64 list index, u64 observation count incl. terminal rejection,
//        u8 status (0 clean, 1 torn, 2 lost framing, 3 container error).
//   3 frame: position, text channel, u8 snapshot, u64 epoch, u64 seq, i64 frameMs,
//        u64 recvNs, u8 clockValid, text continuity, u8 anchored, u32 row count, rows.
//   Row: u8 presence bits 0..5 in field order, fixed slots (null = zero bytes):
//        u64 id, i64 ts, i64 price, i64 size, 20 owner bytes, i64 positionSize.
//   4 rejection: position, text kind, text code, u8 mask, [u64 recvNs] bit 0, [text channel] bit 1.
// 3 end: u8 reason (1 input_exhausted), u64 last list index. EOF and child success required.
#include <array>
#include <cstdint>
#include <istream>
#include <optional>
#include <string>
#include <vector>

namespace sentinel::hl {
constexpr uint32_t MaxMessage = 128u << 20;
using Owner = std::array<uint8_t, 20>;
struct Position {
    uint64_t entry{}, index{}, offset{};
    bool operator==(const Position&) const = default;
};
struct Prior {
    Position position;
    uint64_t recvNs;
    int64_t frameMs;
};
struct Gap {
    std::string channel, cause;
    std::optional<Prior> after;
    Position revealedAt;
    std::optional<uint64_t> skippedAtObservation;
};
struct Row {
    uint8_t mask{};
    uint64_t id{};
    int64_t ts{}, price{}, size{};
    Owner owner{};
    int64_t positionSize{};
};
struct Frame {
    std::string channel;
    bool snapshot{};
    uint64_t epoch{}, seq{};
    int64_t frameMs{};
    uint64_t recvNs{};
    bool clockValid{};
    std::string continuity;
    bool anchored{};
    std::vector<Row> rows;
};
struct Rejection {
    std::string kind, code;
    std::optional<uint64_t> recvNs;
    std::optional<std::string> channel;
};
enum class Tag : uint8_t { Start = 1, End, Frame, Rejected, Missing, Refused, Cutover };
enum class FileStatus : uint8_t { Clean, Torn, LostFraming, ContainerError };
struct Unit {
    std::vector<Gap> gaps;
    Tag tag{};
    Position position; // index on End is the observation count
    FileStatus status{};
    Frame frame;
    Rejection rejection;
};
struct Expected {
    std::string decoder;
    std::array<uint8_t, 32> digest;
    std::vector<Tag> entries; // Start for a file, otherwise the placeholder tag
};

class PipeReader {
public:
    enum class State { Reading, ProtocolError, Incomplete, Exhausted, Stopped };
    PipeReader(std::istream& input, Expected expected);
    std::optional<Unit> next();
    State state() const { return state_; }
    void stop() { state_ = State::Stopped; }
    bool complete(int exitStatus) const { return state_ == State::Exhausted && exitStatus == 0; }
    size_t messageBytes() const { return buffer_.size() + 4; }

private:
    std::istream& input_;
    Expected expected_;
    std::string buffer_;
    State state_ = State::Reading;
    bool hello_ = false, inFile_ = false;
    uint64_t entry_ = 0, count_ = 0;
    FileStatus status_ = FileStatus::Clean;
    void read(char*, size_t);
    void admit(const Unit&);
};
} // namespace sentinel::hl
