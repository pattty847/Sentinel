#include "AnchorResumeCheck.hpp"
#include "roller/AnchorStore.hpp"
#include "roller/Roller.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "Crc32.hpp"
#include <QDateTime>
#include <QTimeZone>
#include <fstream>

namespace sentinel::roller::gate {
namespace fs = std::filesystem;
using nlohmann::json;
namespace {
constexpr int64_t Quarter = 900'000, Day = 86'400'000, Minute = 60'000;
std::string bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
std::string name(int64_t ms, const char* format) {
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(format).toStdString();
}
// The recorder section: CBOR followed by its CRC-32 (BookRecorder::exportState).
json recorderState(const ReplayAnchor& a) {
    const auto& b = a.recorder.bytes;
    if (b.size() < 5) throw std::runtime_error("anchor recorder state too short");
    return json::from_cbor(b.begin(), b.end() - 4);
}
// Where the resume's expected minutes start: the anchor's boundary, or earlier
// when the recorder saved minutes it had not committed yet (its committed
// watermark, and the pending minutes awaiting the lateness fence). The resume
// must write those minutes too.
int64_t expectedFrom(const ReplayAnchor& a, const std::string& product, const std::string& layer) {
    int64_t from = a.boundaryMs;
    const auto state = recorderState(a);
    const auto& symbol = state.at("symbols").at(product);
    from = std::min(from, symbol.at("minuteThroughMs").get<int64_t>());
    for (const auto& r : symbol.at("pending"))
        if (r.at("header").at("layer") == layer) from = std::min(from, r.at("bucketStartMs").get<int64_t>());
    return std::max(from, a.identity.fromMs);
}
void rewrite(const fs::path& file, const ReplayAnchor& a) {
    const auto encoded = AnchorStore::encode(a);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(encoded.data()), std::streamsize(encoded.size()));
    if (!out) throw std::runtime_error("anchor rewrite failed");
}
}
std::vector<AnchorCheck> checkAnchors(const fs::path& journal, const fs::path& continuous, const fs::path& scratch,
                                      const std::string& product, int64_t day, const StopResume& stopForTest) {
    const auto date = name(day, "yyyy-MM-dd");
    const auto dir = continuous / product / "anchors" / date;
    std::vector<fs::path> anchors;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".anchor") anchors.push_back(e.path());
    std::sort(anchors.begin(), anchors.end());
    const auto checkpoint = loadCheckpoint(continuous, product);
    if (!checkpoint) throw std::runtime_error("continuous roll has no checkpoint");
    const JournalReader catalog(journal, product);
    std::vector<AnchorCheck> out;
    for (const auto& file : anchors) {
        AnchorCheck c{date + "/" + file.filename().string(), {}, 0};
        try {
            const auto a = AnchorStore::load(file);
            const auto state = json::from_cbor(a.feed.bytes);
            const auto work = scratch / file.stem();
            fs::remove_all(work);
            fs::create_directories(work / product / "anchors" / date);
            fs::copy_file(file, work / product / "anchors" / date / file.filename());
            if (a.boundaryMs != day) {
                // An intraday anchor needs the committed prefix: a checkpoint
                // exactly at its cursor, so there is no overlap to re-read.
                auto cp = *checkpoint;
                const auto key = std::to_string(day);
                cp["days"] = json::object();
                cp["days"][key] = {{"pos", a.pos}, {"committedThroughMs", a.identity.fromMs},
                    {"configHash", a.identity.configHash}, {"fromMs", a.identity.fromMs},
                    {"receiveThroughMs", state.at("receiveThroughMs")}};
                writeCheckpoint(work / product / "roller.json", cp);
            }
            RollOptions o{journal, work, product, a.identity.fromMs, a.identity.toMs};
            o.productWriterLease = true; // the checkpoint follows the recorder watermark, as when serving
            o.anchorReaderForTest = [&](const JournalPos& p) { return std::make_unique<JournalReader>(catalog, p); };
            bool stopped = false; // ended after the anchor after next was written
            o.afterAnchorForTest = [&](int64_t boundary) { stopped = stopped || boundary >= a.boundaryMs + 2 * Quarter; };
            o.cancelled = [&] { return stopped; };
            if (stopForTest)
                o.nextRecord = [&](JournalReader& r, JournalRecord& j) {
                    return r.next(j) && !stopForTest(a.boundaryMs, j.record.time.systemNs / 1'000'000);
                };
            const auto report = roll(o).at("days").at(0);
            if (report.value("anchorBoundaryMs", int64_t{-1}) != a.boundaryMs)
                throw std::runtime_error("not restored: " + report.value("anchorRejection", std::string("no rejection reported")));
            const auto following = a.boundaryMs + Quarter;
            if (following < a.identity.toMs) {
                const auto name = gate::name(following, "HHmm") + ".anchor";
                const auto mine = work / product / "anchors" / date / name, theirs = dir / name;
                // The continuous roll writes it unless the journal ends first.
                if (fs::exists(mine) != fs::exists(theirs)) throw std::runtime_error("next anchor only on one side: " + name);
                if (fs::exists(mine) && bytes(mine) != bytes(theirs)) throw std::runtime_error("next anchor differs: " + name);
            }
            // Expected minutes come from the continuous roll: the anchor's whole
            // quarter, or everything from the anchor on when the resume ran out,
            // from the anchor's own uncommitted minutes on.
            const auto expectedTo = stopped ? std::min(following, a.identity.toMs) : a.identity.toMs;
            for (const auto* layer : {"near", "deep"}) {
                const auto from = expectedFrom(a, product, layer);
                const auto expected = recording::Hmc2Store::readRange(continuous, product, layer, Minute,
                                                                      from, expectedTo).size();
                const auto window = diff(work, continuous, product, layer, from, expectedTo, Minute, true);
                if (window.at("mismatching").get<uint64_t>() || window.at("matching").get<uint64_t>() != expected)
                    throw std::runtime_error(std::string("quarter minutes differ layer=") + layer + " expected=" +
                        std::to_string(expected) + " matching=" + window.at("matching").dump() +
                        " mismatching=" + window.at("mismatching").dump());
                const auto rows = recording::Hmc2Store::readRange(work, product, layer, Minute, day, day + Day);
                if (rows.empty()) continue;
                const auto d = diff(work, continuous, product, layer, rows.front().bucketStartMs,
                                    rows.back().bucketStartMs + Minute, Minute, true);
                if (d.at("mismatching").get<uint64_t>() || d.at("matching").get<uint64_t>() != rows.size())
                    throw std::runtime_error(std::string("minutes differ layer=") + layer + " mismatching=" +
                                             d.at("mismatching").dump() + " matching=" + d.at("matching").dump());
                c.rows += rows.size();
            }
            if (!stopped) {
                const auto key = std::to_string(day);
                const auto through = [&](const fs::path& root) {
                    const auto cp = loadCheckpoint(root, product);
                    return cp && cp->at("days").contains(key) ? cp->at("days").at(key).value("committedThroughMs", int64_t{0})
                                                              : int64_t{0};
                };
                if (through(work) != through(continuous))
                    throw std::runtime_error("terminal watermark " + std::to_string(through(work)) + " != continuous " +
                                             std::to_string(through(continuous)));
            }
            fs::remove_all(work);
        } catch (const std::exception& e) {
            c.problem = e.what();
        }
        out.push_back(std::move(c));
    }
    return out;
}
void flipLastByte(const fs::path& anchor) {
    auto b = bytes(anchor);
    if (b.empty()) throw std::runtime_error("empty anchor");
    b.back() = char(b.back() ^ 0x01);
    std::ofstream(anchor, std::ios::binary | std::ios::trunc).write(b.data(), std::streamsize(b.size()));
}
void dropPendingMinutes(const fs::path& anchor) {
    auto a = AnchorStore::load(anchor);
    auto state = recorderState(a);
    for (auto& [name, symbol] : state.at("symbols").items()) {
        if (symbol.at("pending").empty()) throw std::runtime_error("anchor has no pending minute");
        symbol["pending"] = json::array();
    }
    auto bytes = json::to_cbor(state);
    const auto crc = sentinel::crc32(bytes.data(), bytes.size());
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(crc >> (i * 8)));
    a.recorder.bytes = std::move(bytes);
    rewrite(anchor, a);
}
void shiftPredecessor(const fs::path& anchor, int64_t delta) {
    auto a = AnchorStore::load(anchor);
    auto state = json::from_cbor(a.feed.bytes);
    auto& predecessor = state["feed"]["continuity"]["predecessor"];
    if (!predecessor.is_number_unsigned()) throw std::runtime_error("anchor has no predecessor");
    predecessor = uint64_t(int64_t(predecessor.get<uint64_t>()) + delta);
    a.feed.bytes = json::to_cbor(state);
    rewrite(anchor, a);
}
} // namespace sentinel::roller::gate
