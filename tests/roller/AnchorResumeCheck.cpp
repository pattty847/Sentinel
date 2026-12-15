#include "AnchorResumeCheck.hpp"
#include "roller/AnchorStore.hpp"
#include "roller/Roller.hpp"
#include "servermodel/Hmc2Store.hpp"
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
void rewrite(const fs::path& file, const ReplayAnchor& a) {
    const auto encoded = AnchorStore::encode(a);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(encoded.data()), std::streamsize(encoded.size()));
    if (!out) throw std::runtime_error("anchor rewrite failed");
}
}
std::vector<AnchorCheck> checkAnchors(const fs::path& journal, const fs::path& continuous, const fs::path& scratch,
                                      const std::string& product, int64_t day) {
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
            o.anchorReaderForTest = [&](const JournalPos& p) { return std::make_unique<JournalReader>(catalog, p); };
            bool next = false;
            o.afterAnchorForTest = [&](int64_t boundary) { next = next || boundary > a.boundaryMs; };
            o.cancelled = [&] { return next; };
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
            for (const auto* layer : {"near", "deep"}) {
                const auto rows = recording::Hmc2Store::readRange(work, product, layer, Minute, day, day + Day);
                if (rows.empty()) continue;
                const auto d = diff(work, continuous, product, layer, rows.front().bucketStartMs,
                                    rows.back().bucketStartMs + Minute, Minute, true);
                if (d.at("mismatching").get<uint64_t>() || d.at("matching").get<uint64_t>() != rows.size())
                    throw std::runtime_error(std::string("minutes differ layer=") + layer + " mismatching=" +
                                             d.at("mismatching").dump() + " matching=" + d.at("matching").dump());
                c.rows += rows.size();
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
void setStartRejected(const fs::path& anchor, bool value) {
    auto a = AnchorStore::load(anchor);
    auto state = json::from_cbor(a.feed.bytes);
    state["feed"]["continuity"]["startRejected"] = value;
    a.feed.bytes = json::to_cbor(state);
    rewrite(anchor, a);
}
} // namespace sentinel::roller::gate
