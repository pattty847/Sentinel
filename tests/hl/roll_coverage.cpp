// Aggregate evidence for real_roll.py. Read persisted coverage directly, including flags.
#include "hl/Delivery.hpp"
#include "servermodel/ChunkService.hpp"
#include <QCoreApplication>
#include <QProcess>
#include <iostream>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc == 7 && app.arguments()[1] == "--fixture") {
        const auto args = app.arguments();
        return QProcess::execute(args[2], {"-B", args[3], "--fixture", app.applicationFilePath(),
                                           args[4], args[5], args[6]});
    }
    if (argc != 4) return 2;
    using namespace recording;
    using sentinel::hl::Product;
    const auto start = std::stoll(argv[2]), end = std::stoll(argv[3]);
    ChunkService cold(argv[1], {});
    for (const auto& layer : {"near", "deep"}) {
        const auto records = Hmc2Store::readRange(argv[1], Product, layer, 60'000, start, end);
        if (records.empty()) return 1;
        const auto first = records.front().bucketStartMs;
        const heatmap::ChunkKey key{Product, std::string("hmc2.") + layer, 60'000, first - first % 3'600'000};
        const auto frame = heatmap::decodeChunk(*cold.serve(key, 0));
        if (frame.kind != heatmap::ChunkKind::Chunk || frame.state.sealed ||
            heatmap::bucketState(frame.columns, first) != heatmap::BucketState::NotLoaded)
            return 1;
        for (const auto& r : records)
            std::cout << layer << ' ' << r.bucketStartMs << ' ' << r.observedMs << ' ' << r.flags << '\n';
    }
}
