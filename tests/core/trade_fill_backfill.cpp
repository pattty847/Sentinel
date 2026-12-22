// Explicit historical pass. Reads only gap_list and the selected public reply
// archive. Paths in the audit are descriptive and never opened.
#include "flow/TradeFill.hpp"
#include "flow/TradeFillInternal.hpp"
#include <QDateTime>
#include <QFileInfo>
#include <deque>
#include <fstream>
#include <iostream>
#include <set>

namespace {
namespace fs = std::filesystem;
using namespace sentinel::flow;
using namespace sentinel::flow::fill;
using detail::number;
using detail::require;
using nlohmann::json;
using Key = std::tuple<std::string, uint64_t, uint64_t>;

struct Options {
    fs::path audit, output, fixtures;
    bool exchange = false;
};

Options options(std::span<const std::string_view> args) {
    Options opt;
    while (!args.empty()) {
        const auto key = args.front();
        args = args.subspan(1);
        if (key == "--public") {
            require(!opt.exchange, "duplicate --public");
            opt.exchange = true;
            continue;
        }
        require(!args.empty() && !args.front().empty(), "missing option value");
        if (key == "--audit" && opt.audit.empty()) opt.audit = args.front();
        else if (key == "--output" && opt.output.empty()) opt.output = args.front();
        else if (key == "--fixtures" && opt.fixtures.empty()) opt.fixtures = args.front();
        else throw std::runtime_error("unknown or duplicate option");
        args = args.subspan(1);
    }
    require(!opt.audit.empty() && opt.output.is_absolute() && opt.output != opt.output.root_path() &&
            opt.exchange == opt.fixtures.empty(),
            "usage: trade_fill_backfill --audit FILE --output ABSOLUTE_DIR (--fixtures JSONL | --public)");
    return opt;
}

Execution neighbour(const json& v) {
    const auto& side = v.at("aggressor");
    require(side == "buy" || side == "sell", "invalid audit aggressor");
    require(v.at("ms").is_number_unsigned() && v.at("ms").get<uint64_t>() <= INT64_MAX,
            "invalid audit timestamp");
    return {number(v.at("id").get<std::string>()), v.at("ms"), v.at("price"), v.at("size"),
            side == "buy" ? Side::Buy : Side::Sell};
}

struct Archive {
    std::map<Key, std::deque<json>> pages;
    int64_t modified = 0, observed = 0;

    void load(const fs::path& path) {
        modified = QFileInfo(QString::fromStdU16String(path.u16string())).lastModified().toMSecsSinceEpoch();
        std::ifstream input(path);
        std::string line;
        while (std::getline(input, line)) {
            auto row = json::parse(line);
            const auto& ids = row.at("gap");
            require(ids.is_array() && ids.size() == 2, "invalid archived gap");
            const auto first = number(ids[0].get<std::string>()), last = number(ids[1].get<std::string>());
            require(first && first <= last && last <= UINT64_MAX - 2, "invalid archived interval");
            const Key key{row.at("product"), first, last};
            pages[key].push_back(std::move(row));
        }
        require(input.eof() && !input.bad() && !pages.empty(), "unreadable or empty reply archive");
    }

    CoinbaseTradePage fetch(const Request& req) {
        const auto url = "https://" + std::string(CoinbaseRestClient::exchangeHost) + "/products/" + req.product +
                         "/trades?after=" + std::to_string(req.after) + "&limit=" + std::to_string(req.limit);
        for (auto& [key, rows] : pages) {
            const auto& [product, first, last] = key;
            if (product != req.product || rows.empty() || rows.front().at("url") != url ||
                req.after > last + 2 || req.after - req.limit < first - 1) continue;
            const auto& row = rows.front();
            require(row.at("status").is_number_unsigned() && row.at("status").get<uint64_t>() <= 599,
                    "invalid archive HTTP status");
            observed = row.value("fetched_ms", modified);
            CoinbaseTradePage page{row.at("status"), row.at("body"),
                                   row.contains("cb_after") && !row["cb_after"].is_null()
                                       ? row["cb_after"].get<std::string>() : std::string{}};
            rows.pop_front();
            return page;
        }
        throw std::runtime_error("no matching archived page");
    }
};

std::vector<Gap> select(const Options& opt, const Archive& archive) {
    std::ifstream in(opt.audit);
    const auto audit = json::parse(in);
    const auto& products = audit.at("products");
    require(products.is_object(), "expected audit products");
    std::vector<Gap> gaps;
    std::set<Key> selected;
    for (auto& [product, entry] : products.items()) {
        const auto& list = entry.at("gap_list");
        require(list.is_array(), "expected gap_list");
        for (const auto& row : list) {
            Gap gap{product, neighbour(row.at("a")), neighbour(row.at("b"))};
            detail::check(gap);
            const Key key{product, gap.a.id + 1, gap.b.id - 1};
            require(number(row.at("first_id").get<std::string>()) == std::get<1>(key) &&
                    number(row.at("last_id").get<std::string>()) == std::get<2>(key), "audit id range mismatch");
            if (!opt.exchange && !archive.pages.contains(key)) continue;
            require(selected.insert(key).second, "duplicate audit gap");
            gaps.push_back(gap);
        }
    }
    require(opt.exchange || selected.size() == archive.pages.size(), "archived gap not in audit");
    return gaps;
}
} // namespace

int tradeFillBackfill(std::span<const std::string_view> args, std::ostream& out, std::ostream& error) {
    try {
        const auto opt = options(args);
        Archive archive;
        if (!opt.exchange) archive.load(opt.fixtures);
        const auto gaps = select(opt, archive);
        // An archive with no acquisition timestamps cannot certify two absences
        // by waiting on this virtual clock. Both pages retain the same file time.
        int64_t clock = archive.modified;
        Fixture fixture{[&](const Request& req) { return archive.fetch(req); }, [&] { return clock; },
                        [&](auto delay, auto) { clock += delay.count(); }, [&] { return archive.observed; }};
        const auto results = opt.exchange ? backfill(opt.output, gaps) : replay(opt.output, gaps, fixture);
        json rows = json::array();
        uint64_t filled = 0, gone = 0, open = 0, pages = 0, requests = 0;
        const auto add = [](uint64_t& total, uint64_t count) {
            require(total <= UINT64_MAX - count, "report overflow");
            total += count;
        };
        for (const auto& r : results) {
            rows.push_back({{"product", r.gap.product}, {"a", std::to_string(r.gap.a.id)},
                            {"b", std::to_string(r.gap.b.id)}, {"pages", r.pages}, {"requests", r.requests},
                            {"filled", r.filled}, {"gone", r.gone}, {"open", r.open}, {"error", r.error}});
            add(filled, r.filled); add(gone, r.gone); add(open, r.open); add(pages, r.pages); add(requests, r.requests);
        }
        out << json{{"source", opt.exchange ? "exchange" : "fixture"}, {"gaps", std::move(rows)},
                    {"filled", filled}, {"gone", gone}, {"open", open}, {"pages", pages}, {"requests", requests}}
                   .dump(2) << '\n';
        return open ? 2 : 0;
    } catch (const std::exception& e) {
        error << "trade_fill_backfill: " << e.what() << '\n';
        return 1;
    }
}

#ifdef SENTINEL_TRADE_FILL_TOOL
int main(int argc, char** argv) {
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    return tradeFillBackfill(args, std::cout, std::cerr);
}
#endif
