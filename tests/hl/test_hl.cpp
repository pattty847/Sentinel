#include "hl/L4Reducer.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include <sstream>

using namespace sentinel::hl;
namespace {
std::string le(uint64_t value, int n = 8) {
    std::string s;
    for (int i = 0; i < n; ++i) s.push_back(static_cast<char>((value >> (8 * i)) & 255));
    return s;
}
std::string msg(int kind, std::string body) {
    return le(body.size() + 1, 4) + le(kind, 1) + body;
}
const Expected expected{"id", {}, {Tag::Start}};
const auto hello = msg(1, le(1, 2) + le(2, 2) + "id" + std::string(32, 0));
const auto start = msg(2, le(0, 1) + le(1, 1) + le(0));
const auto endFile = msg(2, le(0, 1) + le(2, 1) + le(0) + le(1) + le(0, 1));
const auto end = msg(3, le(1, 1) + le(0));
std::string rejection(int index) {
    return msg(2, le(0, 1) + le(4, 1) + le(0) + le(index) + le(0) +
                  le(8, 2) + "contract" + le(1, 2) + "x" + le(0, 1));
}
const auto prefix = hello + start + rejection(0);
const auto valid = prefix + endFile + end;

TEST(Pipe, admission) {
    auto fails = [](std::string bytes, int count, Expected plan = expected) {
        std::istringstream in(bytes);
        PipeReader p(in, plan);
        for (int i = 0; i < count; ++i) ASSERT_TRUE(p.next());
        EXPECT_FALSE(p.next());
        EXPECT_EQ(p.state(), PipeReader::State::ProtocolError);
        EXPECT_FALSE(p.next());
        EXPECT_FALSE(p.complete(0));
    };
    fails(hello + le(0, 4), 0);
    fails(hello + msg(2, start.substr(5) + "extra"), 0);
    fails(hello + msg(2, "x"), 0);
    fails(hello + hello, 0);
    fails(hello + start + rejection(1), 1);
    fails(prefix + rejection(0), 2);
    fails(hello + start + endFile, 1);
    fails(prefix + msg(2, le(0, 1) + le(2, 1) + le(0) + le(1) + le(3, 1)), 2);
    fails(hello + msg(2, le(0, 1) + le(5, 1) + le(0)), 0);
    fails(hello + msg(2, le(0, 1) + le(1, 1) + le(1)), 0);
    fails(hello + le(MaxMessage + 1, 4), 0);
    auto plan = expected;
    plan.decoder = "ix";
    fails(valid, 0, plan);
    plan = expected;
    plan.digest[31] = 1;
    fails(valid, 0, plan);
    plan = expected;
    plan.entries.push_back(Tag::Missing);
    fails(valid, 3, plan);
    fails(prefix + endFile + msg(3, le(1, 1) + le(1)), 3);
    fails(prefix + endFile + msg(3, le(2, 1) + le(0)), 3);
    fails(valid + "x", 3);
}

TEST(Pipe, eof_without_end_refused) {
    for (size_t n = 0; n < valid.size(); ++n) {
        std::istringstream in(valid.substr(0, n));
        PipeReader p(in, expected);
        while (p.next()) {}
        EXPECT_EQ(p.state(), PipeReader::State::Incomplete);
        EXPECT_FALSE(p.complete(0));
    }
}
TEST(Pipe, nonzero_exit_refused) {
    std::istringstream in(valid);
    PipeReader p(in, expected);
    int n = 0;
    while (p.next()) ++n;
    EXPECT_EQ(n, 3);
    EXPECT_TRUE(p.complete(0));
    EXPECT_FALSE(p.complete(1));
}
TEST(Pipe, stopped_is_not_complete) {
    std::istringstream in(valid);
    PipeReader p(in, expected);
    ASSERT_TRUE(p.next());
    p.stop();
    EXPECT_FALSE(p.next());
    EXPECT_FALSE(p.complete(0));
}

Row up(uint64_t id, int64_t price, int64_t size) { return {31, id, 10, price, size, {}, 0}; }
Unit frame(bool snapshot, std::vector<Row> rows) {
    Unit u;
    u.tag = Tag::Frame;
    u.frame.channel = "order_book";
    u.frame.snapshot = snapshot;
    u.frame.anchored = true;
    u.frame.rows = std::move(rows);
    return u;
}
const auto snap = frame(true, {up(10, 100, 3), up(11, 100, 5), up(12, 101, -6)});

TEST(Reducer, price_round_trip_boundary) {
    L4Reducer book;
    constexpr int64_t last = 999'999'999'999'999'872;
    auto result = book.apply(frame(true, {up(1, last, 1), up(2, 103, -5)}));
    auto levels = toLevels(result.batch);
    ASSERT_EQ(levels.size(), 2u);
    EXPECT_FALSE(levels[0].isBid);
    EXPECT_EQ(levels[0].price, 10.3);
    EXPECT_EQ(levels[0].size, 0.00005);
    EXPECT_TRUE(levels[1].isBid);
    EXPECT_EQ(std::llround(levels[1].price * 10), last);
    for (auto p = last + 1; p < 1'000'000'000'000'000'000; ++p)
        EXPECT_EQ(book.apply(frame(true, {up(1, p, 1)})).change, Result::Change::Invalid);
    book.apply(snap);
    EXPECT_EQ(book.apply(frame(false, {up(2, (1LL << 53) + 1, 2)})).change, Result::Change::Invalid);
    EXPECT_FALSE(book.usable());
}

TEST(Reducer, whole_frame) {
    auto bad = up(7, 10, 1);
    for (int mask = 0; mask < 64; ++mask) {
        if (mask == 31) continue;
        bad.mask = mask;
        L4Reducer b;
        b.apply(snap);
        EXPECT_EQ(b.apply(frame(true, {bad})).change, Result::Change::Invalid);
        if (mask == 1) continue;
        b.apply(snap);
        EXPECT_EQ(b.apply(frame(false, {up(12, 7, 1), bad})).change, Result::Change::Invalid);
        EXPECT_EQ(b.counters().begin()->second.updates, 0u);
    }
    for (auto rows : std::vector<std::vector<Row>>{
             {{1, 10}, up(10, 100, 2)}, {{1, 99}, {1, 99}}, {up(1, 0, 1)}, {up(1, -1, 1)},
             {up(1, 10, 0)}, {up(1, 10, INT64_MIN)}, {up(1, 10, INT64_MAX)}}) {
        L4Reducer b;
        b.apply(snap);
        auto r = b.apply(frame(false, rows));
        EXPECT_TRUE(r.dropped);
        EXPECT_TRUE(r.batch.empty());
        EXPECT_TRUE(b.orders().empty());
        EXPECT_TRUE(b.levels().empty());
        EXPECT_EQ(b.apply(frame(false, {up(1, 2, 3)})).change, Result::Change::Ignored);
        EXPECT_EQ(b.counters().begin()->second.invalid, 1u);
    }
}
TEST(Reducer, checked_sums) {
    constexpr int64_t big = 999'999'999'999'999'999;
    auto s = frame(true, {});
    for (int i = 0; i < 9; ++i) s.frame.rows.push_back(up(i, 1, big));
    L4Reducer b;
    b.apply(s);
    auto r = b.apply(frame(false, {up(10, 1, big), {1, 0}}));
    EXPECT_EQ(r.batch, (Levels{{{1, 1}, 9 * big}}));
    EXPECT_EQ(b.apply(frame(false, {up(11, 1, big)})).change, Result::Change::Invalid);
    s.frame.rows.push_back(up(11, 1, big));
    EXPECT_EQ(b.apply(s).change, Result::Change::Invalid);
}
TEST(Reducer, touched_levels) {
    L4Reducer b;
    b.apply(snap);
    auto r = b.apply(frame(false, {{1, 10}, up(3, 100, 3), up(12, 102, 6)}));
    EXPECT_EQ(r.batch, (Levels{{{-1, 101}, 0}, {{1, 100}, 8}, {{1, 102}, 6}}));
    EXPECT_EQ(b.levels().size(), 2u);
    EXPECT_TRUE(b.orders().contains(3));
    EXPECT_FALSE(b.orders().contains(10));
    auto empty = b.apply(frame(false, {{1, 999}}));
    EXPECT_EQ(empty.change, Result::Change::Update);
    EXPECT_TRUE(empty.batch.empty());
    auto c = b.counters().begin()->second;
    EXPECT_EQ(c.unknown, 1u);
    EXPECT_EQ(c.low, 1u);
    EXPECT_EQ(c.price, 1u);
    EXPECT_EQ(c.side, 1u);
    EXPECT_EQ(c.same, 1u);
    b.apply(frame(true, {up(4, 1, 2)}));
    EXPECT_EQ(b.orders().size(), 1u);
    EXPECT_EQ(b.levels().size(), 1u);
}
TEST(Reducer, usability) {
    L4Reducer b;
    for (auto tag : {Tag::Missing, Tag::Refused, Tag::Cutover, Tag::End}) {
        b.apply(snap);
        Unit u;
        u.tag = tag;
        if (tag == Tag::End) u.status = FileStatus::Torn;
        EXPECT_TRUE(b.apply(u).dropped);
        EXPECT_FALSE(b.usable());
    }
    b.apply(snap);
    Unit clean;
    clean.tag = Tag::End;
    EXPECT_FALSE(b.apply(clean).dropped);
    clean.tag = Tag::Rejected;
    EXPECT_FALSE(b.apply(clean).dropped);
    EXPECT_TRUE(b.usable());
    auto u = frame(false, {{1, 10}});
    u.frame.anchored = false;
    EXPECT_EQ(b.apply(u).change, Result::Change::Ignored);
    EXPECT_EQ(b.orders().size(), 3u);
    u = snap;
    u.gaps.push_back({"order_book", "seq_jump", {}, {}, {}});
    auto r = b.apply(u);
    EXPECT_TRUE(r.dropped);
    EXPECT_EQ(r.change, Result::Change::Snapshot);
    EXPECT_TRUE(b.usable());
}
} // namespace
