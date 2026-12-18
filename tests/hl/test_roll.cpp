#include "hl/Roll.hpp"
#include "roller/Roller.hpp"
#include "servermodel/ChunkService.hpp"
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <csignal>
#include <cstdlib>
#include <fstream>
#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace {
namespace fs = std::filesystem;
using namespace sentinel::hl;
using namespace recording;
using nlohmann::json;
using Point = RollOptions::Point;
constexpr int64_t Hour = 3'600'000, Minute = 60'000, Base = 1'797'120'000'000;

std::string contents(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("missing file " + path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

auto files(const fs::path& root) {
    std::map<fs::path, std::string> result;
    for (const auto& f : fs::recursive_directory_iterator(root))
        if (f.is_regular_file()) result.emplace(fs::relative(f.path(), root), contents(f.path()));
    return result;
}

class HlRoll : public testing::Test {
protected:
    QTemporaryDir dir;
    fs::path base;
    RollOptions o;

    void input(const std::string& mode) {
        json list = {{"coin", "BTC"}, {"mode", mode}};
        for (auto kind : {"file", "missing", "file"})
            list["endpoints"]["order_book"]["entries"].push_back({{"kind", kind}});
        std::ofstream(o.list) << list.dump();
    }

    void SetUp() override {
        ASSERT_TRUE(dir.isValid());
        ASSERT_NE(std::getenv("HL_TEST_PYTHON"), nullptr);
        base = dir.path().toStdString();
        o = {std::getenv("HL_TEST_PYTHON"), base/"list", base/"decoder", base/"archive", base/"out", base};
        fs::create_directory(o.archive);
        input("ok");
        std::ofstream(o.decoderIdentity) << R"({"reader": "fixture"})";
    }

    json checkpoint() const {
        return sentinel::roller::loadCheckpoint(o.output, Product).value();
    }

    void checkIdentity() const {
        auto cp = checkpoint();
        EXPECT_EQ(cp.at("product"), "HL-BTC");
        EXPECT_EQ(cp.at("inputListSha256"), QCryptographicHash::hash(
            QByteArray::fromStdString(contents(o.list)), QCryptographicHash::Sha256).toHex().toStdString());
        EXPECT_EQ(cp.at("decoder"), json::parse(contents(o.decoderIdentity)));
        EXPECT_EQ(cp.at("reducerVersion"), 1);
        EXPECT_EQ(cp.at("timeRulesVersion"), 1);
        // Covers both minute-only grids, scales, lateness and one-sided policy.
        EXPECT_EQ(cp.at("configHash"), "c7e809909ad7a9a2b10448befca83372484c49069e44fca91d88f7f54b157be7");
        EXPECT_EQ(cp.at("complete"), false);
        EXPECT_EQ(cp.at("committedThroughMs"), 0);
    }

    void refused() {
        const auto before = files(o.output);
        EXPECT_THROW(roll(o), std::runtime_error);
        EXPECT_EQ(files(o.output), before);
    }
};

TEST_F(HlRoll, FreshRootsAreByteIdentical) {
    fs::create_directory(o.output);
    roll(o);
    const auto first = files(o.output);
    EXPECT_EQ(first.size(), 4u); // lock, checkpoint and two minute files
    EXPECT_EQ(checkpoint().at("complete"), true);
    EXPECT_EQ(checkpoint().at("committedThroughMs"), Base + Hour + Minute);
    refused();
    o.output = base/"second";
    roll(o);
    EXPECT_EQ(files(o.output), first);
}

TEST_F(HlRoll, DecoderSeesIdentityBeforeSendingAnything) {
    input("identity");
    ASSERT_NO_THROW(roll(o));
    EXPECT_EQ(checkpoint().at("complete"), true);
}

TEST_F(HlRoll, NonEmptyAndArchiveAreUntouched) {
    fs::create_directory(o.output);
    std::ofstream(o.output/".hidden") << "keep";
    refused();
    o.output = o.archive;
    refused();
    o.output = o.archive/"subdir";
    EXPECT_THROW(roll(o), std::runtime_error);
    EXPECT_TRUE(fs::is_empty(o.archive));
#ifndef _WIN32
    fs::create_directory_symlink(o.archive, base/"alias");
    o.output = base/"alias"/"subdir";
    EXPECT_THROW(roll(o), std::runtime_error);
    EXPECT_TRUE(fs::is_empty(o.archive));
#endif
}

TEST_F(HlRoll, ProtectedTreeOutsideScratchIsUntouched) {
    o.scratchRoot = base/"scratch";
    const auto protectedTree = base/"scratch-data"/"hmc2";
    fs::create_directory(o.scratchRoot);
    fs::create_directories(protectedTree);
    o.output = protectedTree/"hl-try";
    EXPECT_THROW(roll(o), std::runtime_error);
    EXPECT_TRUE(fs::is_empty(protectedTree));
    o.output = protectedTree/"empty";
    fs::create_directory(o.output);
    refused();
#ifndef _WIN32
    fs::create_directory_symlink(protectedTree, o.scratchRoot/"alias");
    o.output = o.scratchRoot/"alias"/"another";
    EXPECT_THROW(roll(o), std::runtime_error);
    EXPECT_FALSE(fs::exists(protectedTree/"another"));
#endif
}

TEST_F(HlRoll, WrongCoinNeverClaimsBtc) {
    auto list = json::parse(contents(o.list));
    list["coin"] = "ETH";
    std::ofstream(o.list) << list.dump();
    EXPECT_THROW(roll(o), std::runtime_error);
    EXPECT_FALSE(fs::exists(o.output));
}

TEST_F(HlRoll, IncompleteStreamNeverFences) {
    for (auto mode : {"digest", "truncated", "trailing", "failure", "decoder"}) {
        SCOPED_TRACE(mode);
        input(mode);
        o.output = base/(std::string("out-") + mode);
        if (mode == std::string("decoder")) std::ofstream(o.decoderIdentity) << "{}";
        EXPECT_THROW(roll(o), std::runtime_error);
        checkIdentity();
        refused();
    }
}

TEST_F(HlRoll, DiskErrorLeavesIdentity) {
    o.observeForTest = [&](Point p) {
        if (p == Point::Identity) std::ofstream(o.output/Product/"deep-60000") << "obstruction";
    };
    EXPECT_THROW(roll(o), std::runtime_error);
    checkIdentity();
    EXPECT_FALSE(Hmc2Store::readRange(o.output, Product, "near", Minute, Base, Base + Hour).empty());
}

#ifndef _WIN32
// CoreFoundation cannot be used after a bare fork on macOS. Start a new
// executable and require the precise signal, not just an abnormal exit.
std::string executable;

TEST_F(HlRoll, KillAtEachBoundaryRefusesEvenChangedInput) {
    for (Point point : {Point::Identity, Point::Column, Point::BeforeFence}) {
        SCOPED_TRACE(int(point));
        o.output = base/std::to_string(int(point));
        input("ok");
        std::string command = "--crash", which = std::to_string(int(point)), dir = base.string();
        char* args[]{executable.data(), command.data(), which.data(), dir.data(), nullptr};
        pid_t pid;
        ASSERT_EQ(posix_spawnp(&pid, executable.c_str(), nullptr, nullptr, args, environ), 0);
        int status;
        ASSERT_EQ(waitpid(pid, &status, 0), pid);
        ASSERT_TRUE(WIFSIGNALED(status));
        ASSERT_EQ(WTERMSIG(status), SIGKILL);
        checkIdentity();
        size_t columns = 0;
        for (auto layer : {"near", "deep"})
            columns += Hmc2Store::readRange(o.output, Product, layer, Minute, Base, Base + 2 * Hour).size();
        if (point == Point::Identity) EXPECT_EQ(files(o.output).size(), 2u);
        if (point == Point::Column) EXPECT_EQ(columns, 1u);
        input("changed");
        refused();
        input("ok");
        refused();
    }
}
#endif

TEST_F(HlRoll, DirectMinuteCoverage) {
    roll(o);
    for (auto layer : {"near", "deep"}) {
        const auto records = Hmc2Store::readRange(o.output, Product, layer, Minute, Base, Base + 2 * Hour);
        using Coverage = std::map<int64_t, std::pair<uint32_t, uint32_t>>;
        Coverage actual;
        for (const auto& r : records) {
            EXPECT_EQ(r.header.priceScale, 10);
            EXPECT_EQ(r.header.rowTickUnits, layer == std::string("near") ? 10 : 50);
            ASSERT_TRUE(actual.emplace((r.bucketStartMs - Base) / Minute,
                                       std::pair{r.observedMs, r.flags}).second);
        }
        // Lost at 56:20, no bucket 57. Recover at 58:25. The last
        // delivered frame at 61:02 commits minute 60 and no later minute.
        const Coverage expected{{55, {50'000, kPartial | kResynced}}, {56, {20'000, kPartial}},
                                {58, {35'000, kPartial | kResynced}}, {59, {60'000, 0}},
                                {60, {60'000, 0}}};
        EXPECT_EQ(actual, expected);
        EXPECT_FALSE(fs::exists(o.output/Product/(std::string(layer) + "-3600000")));
    }
}

TEST_F(HlRoll, ColdServiceCannotClaimMinutes) {
    roll(o);
    ChunkService cold(o.output, {});
    for (auto layer : {"near", "deep"}) {
        ASSERT_FALSE(Hmc2Store::readRange(o.output, Product, layer, Minute, Base, Base + Hour).empty());
        const heatmap::ChunkKey key{Product, std::string("hmc2.") + layer, Minute, Base};
        const auto frame = heatmap::decodeChunk(*cold.serve(key, 0));
        ASSERT_EQ(frame.kind, heatmap::ChunkKind::Chunk) << frame.message;
        EXPECT_FALSE(frame.state.sealed);
        EXPECT_EQ(frame.state.committedThroughMs, 0);
        for (int m : {55, 57, 59})
            EXPECT_EQ(heatmap::bucketState(frame.columns, Base + m * Minute), heatmap::BucketState::NotLoaded);
    }
}

TEST(HlFence, DrainThenCheckThenTakeMinimumNeverRegress) {
    struct Spy {
        std::string calls;
        uint64_t errors = 0;
        int64_t nearMs = 3 * Minute;
        void drain() { calls += "drain "; }
        BookRecorder::Stats stats() {
            calls += "stats ";
            return {0, 0, 0, 0, errors};
        }
        BookRecorder::Watermarks watermarks(const std::string& product, const std::string& layer) {
            EXPECT_EQ(product, Product);
            calls += layer + " ";
            return {layer == "near" ? nearMs : 2 * Minute};
        }
    } spy;
    EXPECT_EQ(fence(spy, Minute), 2 * Minute);
    EXPECT_EQ(spy.calls, "drain stats near deep ");
    EXPECT_EQ(fence(spy, 2 * Minute), 2 * Minute);
    EXPECT_THROW(fence(spy, 3 * Minute), std::runtime_error);
    spy.nearMs = Minute;
    EXPECT_THROW(fence(spy, 2 * Minute), std::runtime_error);
    spy.calls.clear();
    spy.errors = 1;
    EXPECT_THROW(fence(spy, 0), std::runtime_error);
    EXPECT_EQ(spy.calls, "drain stats ");
}
} // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
    executable = argv[0];
    if (argc == 4 && std::string(argv[1]) == "--crash") {
        const fs::path dir = argv[3];
        const auto target = static_cast<Point>(std::stoi(argv[2]));
        RollOptions child{std::getenv("HL_TEST_PYTHON"), dir/"list", dir/"decoder", dir/"archive", dir/argv[2], dir};
        child.observeForTest = [target](Point p) {
            if (p == target) std::raise(SIGKILL);
        };
        roll(child);
        return 1;
    }
#endif
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
