#include "Pipe.hpp"
#include <bit>
#include <cstring>
#include <string_view>
#include <utility>

namespace sentinel::hl {
namespace {
struct ProtocolError {};
struct Incomplete {};
void require(bool ok) {
    if (!ok) throw ProtocolError{};
}

class Cursor {
    std::string_view bytes_;
public:
    explicit Cursor(std::string_view bytes) : bytes_(bytes) {}
    std::string_view take(size_t n) {
        require(bytes_.size() >= n);
        auto result = bytes_.substr(0, n);
        bytes_.remove_prefix(n);
        return result;
    }
    template<class T> T get() {
        auto bytes = take(sizeof(T));
        T value{};
        if constexpr (std::endian::native == std::endian::little)
            std::memcpy(&value, bytes.data(), sizeof(T));
        else
            for (size_t i = 0; i < sizeof(T); ++i)
                reinterpret_cast<char*>(&value)[i] = bytes[sizeof(T) - i - 1];
        return value;
    }
    template<size_t N> auto raw() {
        std::array<uint8_t, N> result;
        std::memcpy(result.data(), take(N).data(), N);
        return result;
    }
    uint8_t byte(uint8_t limit = 255) {
        auto v = get<uint8_t>();
        require(v <= limit);
        return v;
    }
    std::string text() {
        auto s = take(get<uint16_t>());
        require(!s.empty());
        return std::string(s);
    }
    void done() const { require(bytes_.empty()); }
    Position position() { return {get<uint64_t>(), get<uint64_t>(), get<uint64_t>()}; }
    Gap gap() {
        Gap g;
        g.channel = text();
        g.cause = text();
        auto mask = byte(3);
        if (mask & 1) g.after = Prior{position(), get<uint64_t>(), get<int64_t>()};
        g.revealedAt = position();
        if (mask & 2) g.skippedAtObservation = get<uint64_t>();
        return g;
    }
    Frame frame() {
        Frame f;
        f.channel = text();
        f.snapshot = byte(1);
        f.epoch = get<uint64_t>();
        f.seq = get<uint64_t>();
        f.frameMs = get<int64_t>();
        f.recvNs = get<uint64_t>();
        f.clockValid = byte(1);
        f.continuity = text();
        f.anchored = byte(1);
        auto n = get<uint32_t>();
        require(n && n <= 2'000'000 && bytes_.size() == n * 61);
        f.rows.reserve(n);
        for (uint32_t i = 0; i < n; ++i)
            f.rows.push_back({byte(63), get<uint64_t>(), get<int64_t>(), get<int64_t>(),
                              get<int64_t>(), raw<20>(), get<int64_t>()});
        return f;
    }
    Rejection rejection() {
        Rejection r;
        r.kind = text();
        r.code = text();
        auto mask = byte(3);
        if (mask & 1) r.recvNs = get<uint64_t>();
        if (mask & 2) r.channel = text();
        return r;
    }
    Unit unit() {
        Unit u;
        for (int n = byte(); n; --n) u.gaps.push_back(gap());
        u.tag = static_cast<Tag>(byte(7));
        require(u.tag >= Tag::Start);
        if (u.tag == Tag::Frame || u.tag == Tag::Rejected) {
            u.position = position();
            if (u.tag == Tag::Frame) u.frame = frame();
            else u.rejection = rejection();
        } else {
            u.position.entry = get<uint64_t>();
            if (u.tag == Tag::End) {
                u.position.index = get<uint64_t>();
                u.status = static_cast<FileStatus>(byte(3));
            }
        }
        done();
        return u;
    }
};
} // namespace

PipeReader::PipeReader(std::istream& input, Expected expected)
    : input_(input), expected_(std::move(expected)) {}

void PipeReader::admit(const Unit& u) {
    require(entry_ < expected_.entries.size() && u.position.entry == entry_ && u.position.index == count_);
    for (const auto& gap : u.gaps) require(gap.revealedAt == u.position);
    if (!inFile_) {
        require(u.tag == expected_.entries[entry_] && (u.tag == Tag::Start || u.tag >= Tag::Missing));
        if (u.tag == Tag::Start) inFile_ = true;
        else ++entry_;
        return;
    }
    if (u.tag == Tag::End) {
        require(u.status == status_);
        ++entry_;
        count_ = 0;
        inFile_ = false;
        status_ = FileStatus::Clean;
        return;
    }
    require(status_ == FileStatus::Clean && (u.tag == Tag::Frame || u.tag == Tag::Rejected));
    if (u.tag == Tag::Rejected) {
        const auto& kind = u.rejection.kind;
        if (kind == "torn_tail") status_ = FileStatus::Torn;
        else if (kind == "framing_lost") status_ = FileStatus::LostFraming;
        else if (kind == "container_error") status_ = FileStatus::ContainerError;
        else require(kind == "contract");
    }
    ++count_;
}

void PipeReader::read(char* dst, size_t n) {
    if (!input_.read(dst, static_cast<std::streamsize>(n))) throw Incomplete{};
}

std::optional<Unit> PipeReader::next() {
    if (state_ != State::Reading) return {};
    try {
        for (;;) {
            char prefix[4];
            read(prefix, sizeof(prefix));
            auto n = Cursor({prefix, sizeof(prefix)}).get<uint32_t>();
            require(n && n <= MaxMessage);
            buffer_.resize(n);
            read(buffer_.data(), n);
            Cursor c(buffer_);
            auto kind = c.byte();
            if (!hello_) {
                require(kind == 1 && c.get<uint16_t>() == 1 && c.text() == expected_.decoder &&
                        c.raw<32>() == expected_.digest);
                c.done();
                hello_ = true;
                continue;
            }
            if (kind == 2) {
                auto u = c.unit();
                admit(u);
                return u;
            }
            require(kind == 3 && c.byte() == 1 && entry_ && !inFile_ &&
                    entry_ == expected_.entries.size() && c.get<uint64_t>() == entry_ - 1);
            c.done();
            require(input_.peek() == std::istream::traits_type::eof());
            if (!input_.eof() || input_.bad()) throw Incomplete{};
            state_ = State::Exhausted;
            return {};
        }
    } catch (ProtocolError&) {
        state_ = State::ProtocolError;
    } catch (Incomplete&) {
        state_ = State::Incomplete;
    } catch (const std::ios_base::failure&) {
        state_ = State::Incomplete;
    }
    return {};
}
} // namespace sentinel::hl
