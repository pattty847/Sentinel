// stdin is a real child pipe. The parent also checks both exit statuses.
// Emit aggregates only. Hash each frame's post-image (all orders on fixtures,
// changed keys plus size on large books, and periodic full checkpoints).
#include "hl/L4Reducer.hpp"
#include <QCryptographicHash>
#include <QtEndian>
#include <algorithm>
#include <iostream>
#include <set>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace sentinel::hl;
namespace {
struct Trace {
    QCryptographicHash hash{QCryptographicHash::Sha256};
    void number(uint64_t n) {
        n = qToLittleEndian(n);
        hash.addData(QByteArrayView(reinterpret_cast<const char*>(&n), 8));
    }
    void frame(const Frame& f, const Result& r, const L4Reducer& book, bool full) {
        number(book.usable());
        number(book.orders().size());
        std::set<uint64_t> ids;
        if (full || f.snapshot) {
            for (const auto& [id, order] : book.orders()) ids.insert(id);
        } else {
            for (const auto& row : f.rows) ids.insert(row.id);
        }
        number(ids.size());
        for (auto id : ids) {
            number(id);
            auto it = book.orders().find(id);
            number(it != book.orders().end());
            if (it != book.orders().end()) {
                const auto& o = it->second;
                number(o.price);
                number(o.size);
                hash.addData(QByteArrayView(reinterpret_cast<const char*>(o.owner.data()), 20));
                number(o.ts);
            }
        }
        number(r.change == Result::Change::Snapshot ? 1 : r.change == Result::Change::Update ? 2 : 0);
        number(r.batch.size());
        for (const auto& [k, q] : r.batch) {
            number(k.first);
            number(k.second);
            number(q);
        }
    }
};

// Pin the exact post-image layout used by the independent Python digest.
bool traceMatches() {
    Unit u;
    u.tag = Tag::Frame;
    u.frame.channel = "order_book";
    u.frame.snapshot = u.frame.anchored = true;
    u.frame.rows.push_back({31, 7, 42, 11, -3, {}, 0});
    L4Reducer book;
    auto result = book.apply(u);
    Trace trace;
    trace.frame(u.frame, result, book, true);
    return trace.hash.result().toHex() == "f79feea670a4c8e60a6bfe557da1f94bce001f8d291c739b803f2a8603468870";
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--check-trace") return traceMatches() ? 0 : 1;
    if (argc != 5) return 1;
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    std::ios::sync_with_stdio(false);
    Expected expected{argv[1], {}, {}};
    auto digest = QByteArray::fromHex(argv[2]);
    if (digest.size() != 32) return 1;
    std::copy(digest.begin(), digest.end(), expected.digest.begin());
    for (char c : std::string(argv[3])) expected.entries.push_back(static_cast<Tag>(c - '0'));
    PipeReader pipe(std::cin, std::move(expected));
    L4Reducer book;
    Trace trace;
    const std::string mode(argv[4]);
    size_t units = 0, frames = 0, peak = 0, bytes = 0, rows = 0;
    while (auto u = pipe.next()) {
        ++units;
        auto r = book.apply(*u);
        bytes = std::max(bytes, pipe.messageBytes());
        if (u->tag != Tag::Frame) continue;
        ++frames;
        peak = std::max(peak, book.orders().size());
        rows = std::max(rows, u->frame.rows.size());
        if (mode != "rate") trace.frame(u->frame, r, book, mode == "full" || frames % 4096 == 0);
    }
    std::cout << units << ' ' << frames << ' ' << peak << ' ' << bytes << ' ' << rows << ' '
              << book.usable() << ' ' << static_cast<int>(pipe.state()) << '\n';
    if (pipe.state() != PipeReader::State::Exhausted) return 2;
    std::cout << trace.hash.result().toHex().constData() << '\n';
    for (const auto& [k, c] : book.counters()) {
        std::cout << std::get<0>(k) << ' ' << std::get<1>(k) << ' ' << std::get<2>(k)
                  << ' ' << c.unknown << ' ' << c.known << ' ' << c.added << ' ' << c.low
                  << ' ' << c.updates << ' ' << c.price << ' ' << c.side << ' ' << c.owner
                  << ' ' << c.time << ' ' << c.reduced << ' ' << c.same << ' ' << c.grew
                  << ' ' << c.invalid << ' ' << c.snapshotRows << '\n';
    }
}
