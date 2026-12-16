// The byte gate's anchor check (see AnchorResumeCheck.hpp). Read-only on the
// journal and the continuous roll; work and mutations only under SCRATCH.
// Not a ctest: scripts/dev/roll-byte-compare.py runs it on real days.
#include "AnchorResumeCheck.hpp"
#include "roller/Roller.hpp"
#include <QCoreApplication>
#include <iostream>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    namespace fs = std::filesystem;
    using namespace sentinel::roller;
    if (argc != 6 && argc != 3) {
        std::cerr << "usage: anchor_resume_check JOURNAL_ROOT CONTINUOUS_ROOT SCRATCH PRODUCT YYYY-MM-DD\n"
                     "       anchor_resume_check flip-crc|shift-predecessor|drop-pending ANCHOR_FILE (a scratch copy)\n";
        return 2;
    }
    try {
        if (argc == 3) {
            const std::string mode = argv[1];
            const auto real = fs::weakly_canonical(argv[2]).string();
            if (real.find("/sentinel-data") != std::string::npos) throw std::runtime_error("refusing a recorded root");
            if (mode == "flip-crc") gate::flipLastByte(argv[2]);
            else if (mode == "shift-predecessor") gate::shiftPredecessor(argv[2], 1);
            else if (mode == "drop-pending") gate::dropPendingMinutes(argv[2]);
            else throw std::runtime_error("unknown mutation: " + mode);
            return 0;
        }
        const fs::path scratch = argv[3];
        const auto real = fs::weakly_canonical(scratch).string();
        if (real.find("/sentinel-data") != std::string::npos || real.find("/data/recording") != std::string::npos)
            throw std::runtime_error("refusing scratch under a recorded or served root");
        const auto checks = gate::checkAnchors(argv[1], argv[2], scratch, argv[4], parseTime(argv[5]));
        size_t bad = 0;
        uint64_t rows = 0;
        for (const auto& c : checks) {
            rows += c.rows;
            if (c.problem.empty()) std::cout << "anchor_ok " << c.anchor << " rows=" << c.rows << '\n';
            else { ++bad; std::cout << "ANCHOR_BAD " << c.anchor << ' ' << c.problem << '\n'; }
        }
        std::cout << "anchors_checked=" << checks.size() << " anchors_bad=" << bad << " rows=" << rows << '\n';
        return bad || checks.empty() ? 1 : 0;
    } catch (const std::exception& e) {
        std::cerr << "anchor_resume_check: " << e.what() << '\n';
        return 2;
    }
}
