#include "TradeHistoryPage.hpp"
#include "servermodel/ServerDataModel.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace TradeHistoryPage {
std::string build(ServerDataModel* model, protocol::tradewire::Page& page, std::stop_token stop) {
    using namespace protocol;
    const int64_t now = model->exchangeNowMs();
    const int64_t through = std::clamp(now, page.startMs, page.endMs);
    if (through > page.startMs) {
        auto snapshot = model->tradeHistorySnapshot(page.symbol, page.startMs, through,
            SentinelProtocol::kTradeHistoryMaxTrades);
        if (snapshot.exceededLimit)
            throw std::length_error("trade history exceeds 100000 trades");
        const int64_t seam = snapshot.retainedFromMs > 0 ?
            std::clamp(snapshot.retainedFromMs, page.startMs, through) : through;
        bool partial = snapshot.invalidRows != 0 || through < page.endMs, building = false;
        if (snapshot.invalidRows)
            sLog_Warning("Skipping invalid live trade history rows: symbol=" << page.symbol
                         << " count=" << snapshot.invalidRows);
        page.coveredFromMs = page.startMs;
        page.coveredToMs = through;
        if (seam > page.startMs) {
            if (snapshot.store) {
                const int64_t journalTo = std::min(through, seam + 1);
                const size_t budget = SentinelProtocol::kTradeHistoryMaxTrades -
                    snapshot.rows.size() - snapshot.invalidRows;
                auto journal = snapshot.store->readTrades(page.symbol, page.startMs, journalTo,
                    budget, stop);
                partial |= journal.partial;
                // A window before the journal can report a floor past its end.
                // Represent unavailable coverage as an empty interval in the request.
                page.coveredFromMs = std::clamp(journal.coveredFromMs, page.startMs, through);
                page.coveredToMs = std::clamp(journal.coveredToMs, page.coveredFromMs, through);
                page.rows = std::move(journal.rows);
                if (page.rows.size() > budget)
                    throw std::length_error("trade history exceeds 100000 trades");
            } else {
                building = true;
                page.coveredFromMs = page.coveredToMs = page.startMs;
            }
        }
        if (seam < through) {
            if (page.coveredToMs < seam) page.coveredFromMs = seam;
            page.coveredToMs = through;
            page.rows.insert(page.rows.end(),
                std::make_move_iterator(snapshot.rows.begin()),
                std::make_move_iterator(snapshot.rows.end()));
        }
        if (page.rows.size() > SentinelProtocol::kTradeHistoryMaxTrades)
            throw std::length_error("trade history exceeds 100000 trades");
        std::unordered_set<std::string> ids;
        ids.reserve(std::min(page.rows.size(), size_t(SentinelProtocol::kTradeHistoryMaxTrades)));
        std::stable_sort(page.rows.begin(), page.rows.end(), [](const auto& a, const auto& b) {
            return a.exchangeMs < b.exchangeMs;
        });
        page.rows.erase(std::remove_if(page.rows.begin(), page.rows.end(), [&](const auto& row) {
            return !row.id.empty() && !ids.insert(row.id).second;
        }), page.rows.end());
        page.status = building ? "building" : partial ? "partial" : "complete";
    } else {
        page.coveredFromMs = page.coveredToMs = page.startMs;
        page.status = "partial";
    }
    return tradewire::encode(page);
}
} // namespace TradeHistoryPage
