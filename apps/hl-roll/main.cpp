// Run with the offline hl package on PYTHONPATH. Capture the expected
// identity separately with the same interpreter (-B -m hl.reader identity).
#include "hl/Roll.hpp"
#include <QCoreApplication>
#include <iostream>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 6) {
        std::cerr << "usage: hl-roll PYTHON INPUTLIST.json IDENTITY.json L4_ROOT FRESH_OUTPUT\n"
                  << "Set SENTINEL_HL_SCRATCH_ROOT to the absolute path of a dedicated scratch directory.\n";
        return 2;
    }
    try {
        sentinel::hl::roll({argv[1], argv[2], argv[3], argv[4], argv[5],
                            qEnvironmentVariable("SENTINEL_HL_SCRATCH_ROOT").toStdString()});
    } catch (const std::exception& e) {
        std::cerr << "hl-roll: " << e.what() << '\n';
        return 1;
    }
}
