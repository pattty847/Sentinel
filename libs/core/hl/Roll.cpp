#include "Roll.hpp"
#include "roller/Roller.hpp"
#include "servermodel/PersistenceIo.hpp"
#include <QCryptographicHash>
#include <QFile>
#include <QProcess>

namespace sentinel::hl {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;
using Point = RollOptions::Point;

QByteArray readFile(const fs::path& path) {
    QFile file(QString::fromStdString(path.string()));
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot open HL input");
    auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError) throw std::runtime_error("cannot read HL input");
    return bytes;
}

QByteArray sha256(const QByteArray& bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}

Expected expectations(const RollOptions& o) {
    const auto bytes = readFile(o.list);
    const auto list = json::parse(bytes.toStdString());
    const auto& endpoints = list.at("endpoints");
    if (list.at("coin") != "BTC" || endpoints.size() != 1)
        throw std::runtime_error("expected BTC order_book input");
    // The child validates canonical form, admission and every file. Bind its
    // hello and final position to the exact list we opened, even if replaced.
    Expected expected;
    const auto digest = sha256(bytes);
    std::copy(digest.begin(), digest.end(), expected.digest.begin());
    expected.decoder = json::parse(readFile(o.decoderIdentity).toStdString()).dump(-1, ' ', true);
    const std::map<std::string, Tag> kinds{{"file", Tag::Start}, {"missing", Tag::Missing},
                                          {"refused", Tag::Refused}, {"cutover", Tag::Cutover}};
    for (const auto& entry : endpoints.at("order_book").at("entries"))
        expected.entries.push_back(kinds.at(entry.at("kind").get<std::string>()));
    if (expected.entries.empty()) throw std::runtime_error("empty HL input list");
    return expected;
}

std::string settingsHash(const recording::RecorderConfig& c) {
    json settings = {{"scale", c.priceScale}, {"floor", c.sizeScale.floor},
                     {"codes", c.sizeScale.codesPerOctave}, {"lateness", c.latenessMs},
                     {"oneSidedSuspectMs", c.oneSidedSuspectMs}};
    for (const auto& l : c.layers)
        settings["layers"].push_back({l.name, l.rowTickUnits, l.lowFrac, l.highMult, l.hourlyRollup});
    return sha256(QByteArray::fromStdString(settings.dump())).toHex().toStdString();
}

fs::path claimRoot(const RollOptions& o) {
    if (!fs::is_directory(o.archive)) throw std::runtime_error("missing HL archive root");
    if (!o.scratchRoot.is_absolute() || !fs::is_directory(o.scratchRoot))
        throw std::runtime_error("set SENTINEL_HL_SCRATCH_ROOT to an existing absolute scratch directory");
    const auto scratch = fs::canonical(o.scratchRoot);
    if (scratch == scratch.root_path()) throw std::runtime_error("refusing filesystem root as HL scratch");
    auto requested = fs::absolute(o.output);
    if (!requested.has_filename()) requested = requested.parent_path();
    if (!requested.has_filename() || requested.filename() == "." || requested.filename() == ".." ||
        fs::is_symlink(requested))
        throw std::runtime_error("expected a plain HL output directory");
    // Resolve the parent once, before checking its ancestry or creating anything.
    const auto parent = fs::canonical(requested.parent_path());
    const auto output = parent / requested.filename();
    bool insideScratch = false;
    for (auto p = parent;; p = p.parent_path()) {
        if (fs::equivalent(p, o.archive)) throw std::runtime_error("output inside HL archive");
        if (fs::equivalent(p, scratch)) insideScratch = true;
        if (p == p.parent_path()) break;
    }
    if (!insideScratch) throw std::runtime_error("HL output outside SENTINEL_HL_SCRATCH_ROOT");
    if (fs::exists(output) && fs::equivalent(output, o.archive))
        throw std::runtime_error("refusing HL archive as output");
    fs::create_directory(output);
    if (!fs::is_empty(output) || !fs::create_directory(output / Product))
        throw std::runtime_error("HL output root must be empty");
    return output;
}

// Blocking reads keep back-pressure on the decoder. A timeout or read error
// must not look like the clean EOF PipeReader checks after input_exhausted.
class Decoder : public std::streambuf {
public:
    explicit Decoder(const RollOptions& o) {
        QStringList args{QString::fromStdString(o.python.string()), "-B", "-m", "hl.pipe",
                         "--list", QString::fromStdString(o.list.string()),
                         "--l4-root", QString::fromStdString(o.archive.string())};
#ifdef Q_OS_UNIX
        args = QStringList{"nice", "-n", "15"} + args;
#endif
        child_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("GIT_OPTIONAL_LOCKS", "0"); // reader identity probes git status
        child_.setProcessEnvironment(env);
        const auto program = args.takeFirst();
        child_.start(program, args, QIODevice::ReadOnly);
        if (!child_.waitForStarted()) throw std::runtime_error("cannot start HL decoder");
    }
    ~Decoder() override {
        if (child_.state() != QProcess::NotRunning) {
            child_.kill();
            child_.waitForFinished();
        }
    }
    int status() const {
        return child_.state() == QProcess::NotRunning && child_.exitStatus() == QProcess::NormalExit
            ? child_.exitCode() : -1;
    }
private:
    int_type underflow() override {
        while (!child_.bytesAvailable() && child_.state() != QProcess::NotRunning) {
            if (!child_.waitForReadyRead(120'000) &&
                (child_.state() != QProcess::NotRunning || child_.error() == QProcess::ReadError))
                throw std::ios_base::failure("HL decoder stalled or failed");
        }
        if (!child_.bytesAvailable()) return traits_type::eof();
        const auto n = child_.read(buffer_, sizeof buffer_);
        if (n <= 0) throw std::ios_base::failure("HL decoder read failed");
        setg(buffer_, buffer_, buffer_ + n);
        return traits_type::to_int_type(*gptr());
    }
    QProcess child_;
    char buffer_[64 * 1024];
};
} // namespace

void roll(const RollOptions& o) {
    auto expected = expectations(o);
    auto cfg = recorderConfig(claimRoot(o));
    const auto path = cfg.root / Product / "roller.json";
    const auto digest = QByteArray(reinterpret_cast<const char*>(expected.digest.data()), expected.digest.size());
    json cp = {{"rollerVersion", 1}, {"product", Product}, {"inputListSha256", digest.toHex().toStdString()},
               {"decoder", json::parse(expected.decoder)}, {"configHash", settingsHash(cfg)},
               {"reducerVersion", 1}, {"timeRulesVersion", 1}, {"committedThroughMs", 0}, {"complete", false}};
    if (o.observeForTest) cfg.publisher = [&](const auto&) { o.observeForTest(Point::Column); };
    // The store constructor locks and syncs the root and its ancestors.
    recording::BookRecorder recorder(cfg);
    int error = 0;
    if (!persistence::syncDirectory(cfg.root, error))
        throw std::system_error(error, std::generic_category(), "HL product directory sync");
    roller::writeCheckpoint(path, cp);
    if (o.observeForTest) o.observeForTest(Point::Identity);

    Decoder child(o);
    std::istream stream(&child);
    PipeReader reader(stream, std::move(expected));
    Delivery<recording::BookRecorder> delivery(recorder);
    while (auto unit = reader.next()) delivery.apply(*unit);
    if (!reader.complete(child.status())) throw std::runtime_error("incomplete HL stream or failed decoder");
    if (o.observeForTest) o.observeForTest(Point::BeforeFence);
    cp["committedThroughMs"] = fence(recorder, cp.at("committedThroughMs").get<int64_t>());
    cp["complete"] = true;
    roller::writeCheckpoint(path, cp);
}
} // namespace sentinel::hl
