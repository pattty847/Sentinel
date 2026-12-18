#include "lab/sketch/Lab.hpp"
#include <QApplication>
#include <QStandardPaths>
#include <QTimer>

int main(int argc, char** argv) {
    QApplication app(argc,argv);
    app.setOrganizationName("Sentinel");
    app.setApplicationName("Sketch Lab");
    const auto root = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (root.isEmpty()) return 1;
    sketch::Lab lab(QDir(root + "/Gestures"));
    lab.show();
    QTimer::singleShot(0, &lab, &sketch::Lab::initialize);
    return app.exec();
}
