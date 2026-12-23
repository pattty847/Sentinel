#include "TradeFillInternal.hpp"
#include "InstrumentSpec.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>

namespace sentinel::flow::fill::detail {
using nlohmann::json;
using namespace std::chrono;

uint64_t number(std::string_view text) {
    uint64_t n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    require(ec == std::errc{} && end == text.data() + text.size() && (text.size() == 1 || text.front() != '0'),
            "invalid unsigned decimal id");
    return n;
}

void check(const Gap& gap) {
    validateInstrumentId(gap.product, Venue::Coinbase);
    require(gap.b.id > gap.a.id && gap.b.id - gap.a.id > 1 && gap.b.id != UINT64_MAX, "invalid gap bounds");
    for (const auto& v : {gap.a, gap.b}) {
        require(v.ms > 0 && std::isfinite(v.price) && v.price > 0 && std::isfinite(v.size) && v.size > 0 &&
                (v.aggressor == Side::Buy || v.aggressor == Side::Sell), "invalid neighbour fields");
    }
    require(gap.a.ms - gap.b.ms <= 1000, "inverted gap times");
}

namespace {
int64_t utc(std::string_view text, uint32_t& subMsNs) {
    require((text.size() == 20 || (text.size() >= 22 && text.size() <= 30 && text[19] == '.')) &&
            text[4] == '-' && text[7] == '-' && text[10] == 'T' && text[13] == ':' && text[16] == ':' &&
            text.back() == 'Z', "invalid UTC time");
    const auto digits = [&](size_t start, size_t count) {
        unsigned value = 0;
        for (char c : text.substr(start, count)) {
            require(c >= '0' && c <= '9', "invalid UTC digit");
            value = value * 10 + (c - '0');
        }
        return value;
    };
    const auto date = year{int(digits(0, 4))} / month{digits(5, 2)} / day{digits(8, 2)};
    const auto h = digits(11, 2), m = digits(14, 2), s = digits(17, 2);
    require(date.ok() && h < 24 && m < 60 && s < 60, "invalid UTC date or time");
    const auto fraction = text.size() == 20 ? 0 : text.size() - 21;
    auto sub = digits(20, fraction);
    for (size_t i = fraction; i < 9; ++i) sub *= 10;
    subMsNs = sub % 1'000'000;
    const auto time = sys_days{date} + hours{h} + minutes{m} + seconds{s} + milliseconds{sub / 1'000'000};
    const auto ms = time.time_since_epoch().count();
    require(ms > 0, "invalid exchange timestamp");
    return ms;
}

double decimal(const json& field) {
    const auto& value = field.get_ref<const std::string&>();
    const auto dot = value.find('.');
    require(!value.empty() && dot != 0 && dot != value.size() - 1 &&
            value.find_first_not_of("0123456789.") == std::string::npos &&
            (dot == std::string::npos || value.find('.', dot + 1) == std::string::npos), "invalid plain decimal");
    // The feed converts the entire decimal string with strtod. Integer scaling
    // followed by division can differ by one binary64 ULP.
    char* end = nullptr;
    const auto v = std::strtod(value.c_str(), &end);
    require(end == value.data() + value.size() && std::isfinite(v) && v > 0, "invalid price or size");
    return v;
}

Execution trade(const json& row, const std::string& product, uint32_t& subMsNs) {
    // Exchange often omits product_id. In that case the exact URL binds the row.
    for (const auto* key : {"product_id", "product"})
        require(!row.contains(key) || row.at(key) == product, "wrong trade product");
    const auto& id = row.at("trade_id");
    const auto& side = row.at("side");
    require(side == "buy" || side == "sell", "invalid maker side");
    return {id.is_number_unsigned() ? id.get<uint64_t>() : number(id.get_ref<const std::string&>()),
            utc(row.at("time").get_ref<const std::string&>(), subMsNs), decimal(row.at("price")), decimal(row.at("size")),
            side == "buy" ? Side::Sell : Side::Buy};
}

json rows(const Page& page) {
    const auto& body = page.reply.body;
    require(body.size() <= CoinbaseTradePage::maxBytes, "oversize page");
    std::set<std::string> keys;
    auto array = json::parse(body, [&](int depth, json::parse_event_t event, json& value) {
        require(depth <= 2, "nested trade data");
        if (event == json::parse_event_t::object_start) keys.clear();
        if (event == json::parse_event_t::key)
            require(keys.insert(value.get<std::string>()).second, "duplicate trade field");
        return true;
    });
    require(array.is_array() && array.size() <= page.request.limit, "invalid trade page");
    if (array.empty()) throw Retry("missing neighbour");
    return array;
}
} // namespace

// Used on acquisition and on every read. A successful return proves the full
// chain, including the exact fields of both bounds. No prefix can be published.
Evidence validate(const Gap& gap, const std::function<Page(const Request&)>& next) {
    check(gap);
    Evidence result{gap};
    uint64_t after = gap.b.id + 1;
    int64_t earliest = INT64_MAX;
    while (after > gap.a.id) {
        Request request{gap.product, after, unsigned(std::min<uint64_t>(1000, after - gap.a.id))};
        Page page = next(request);
        require(page.request == request, "broken request chain");
        require(page.fetchedMs > 0 && (result.pages.empty() || page.fetchedMs >= result.pages.back().fetchedMs),
                "invalid fetch time");
        require(page.reply.status == 200, "unsuccessful page");
        const auto parsed = rows(page);
        require(page.reply.error.empty(), "unsuccessful page");
        const auto cursor = number(page.reply.cbAfter);
        for (const auto& row : parsed) {
            uint32_t subMsNs;
            const Execution v = trade(row, gap.product, subMsNs);
            result.subMsNs.emplace(v.id, subMsNs);
            require(v.id < after, "duplicate or unordered trade");
            if ((after == gap.b.id + 1 && v.id != gap.b.id) || (after > gap.a.id && v.id < gap.a.id))
                throw Retry("missing neighbour");
            require(v.ms - earliest <= 1000, "inverted exchange times");
            earliest = std::min(earliest, v.ms);
            // A skipped id can leave room for older rows below a. Validate
            // those too, without importing them or inferring other absences.
            if (v.id >= gap.a.id && after - v.id > 1) result.missing.push_back({v.id + 1, after - 1});
            if (v.id == gap.b.id) require(v == gap.b, "upper neighbour mismatch");
            else if (v.id == gap.a.id) require(v == gap.a, "lower neighbour mismatch");
            else if (v.id > gap.a.id) result.fills.push_back(v);
            after = v.id;
        }
        // An honest next page can skip an id. A cursor skipping past the last
        // row would instead manufacture an absence without requesting it.
        require(cursor == after, "invalid CB-AFTER");
        result.pages.push_back(std::move(page));
    }
    return result;
}
} // namespace sentinel::flow::fill::detail
