#include <QCoreApplication>
#include <QDir>
#include <cstdio>
#include <exception>
#include <string_view>
#include "SentinelServerApp.hpp"
#include "SentinelLogging.hpp"
#include "SentinelLogSink.hpp"
#include "ConfigLoader.hpp"

int main(int argc, char *argv[]) {
    // Validate arguments before the log sink creates a run log and updates the latest link.
    constexpr int kUsageError = 2;
    constexpr char kUsage[] =
        "Usage: sentinel-server [--require-recording] [-h | --help]\n"
        "  With no options, load config/server_config.yaml and start the server.\n"
        "  --require-recording  Require recording in the configured directory or exit 75.\n"
        "  -h, --help           Show this help and exit without starting the server.\n";
    bool requireRecording = false;
    bool showHelp = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--require-recording") {
            requireRecording = true;
        } else if (arg == "--help" || arg == "-h") {
            showHelp = true;
        } else {
            std::fputs(kUsage, stderr);
            return kUsageError;
        }
    }
    if (showHelp) {
        std::fputs(kUsage, stdout);
        return 0;
    }

    sentinel::logging::installLogSink("sentinel-server", argc, argv);
    sLog_App("Starting Sentinel Server...");

    QCoreApplication app(argc, argv);

    ServerConfig serverConfig;
    if (!ConfigLoader::loadServerConfig("config/server_config.yaml", &serverConfig)) {
        sLog_Warning("Server config not loaded, using defaults: path=config/server_config.yaml"
                     << " cwd=" << QDir::currentPath());
    }
    ConfigLoader::loadServerConfig("config/.server_config.yaml", &serverConfig);

    // Fail invalid listener configuration before recording or feeds can start.
    try {
        SentinelStreamServer::validateBindAddress(serverConfig);
    } catch (const std::exception& e) {
        sLog_Error("Invalid server.bind_address: address=" << serverConfig.bindAddress
                   << " error=" << e.what());
        return 1;
    }

    // --require-recording (used by the launchd service): record to the configured
    // directory or exit with EX_TEMPFAIL (75) so launchd retries. Never fall back
    // to the system disk: an unmounted T7 or a missing Full Disk Access grant
    // (TCC denies the access, not the existence check) must not move recording.
    if (requireRecording) {
        if (const auto problem = SentinelServerApp::requiredRecordingProblem(serverConfig); !problem.empty()) {
            sLog_Error("Recording required but " << problem << "; exiting for retry");
            return 75;
        }
    }

    SentinelServerApp serverApp(serverConfig);
    if (!serverApp.initialize(SentinelServerApp::TradeFills::PublicExchange)) {
        sLog_Error("Failed to initialize server application");
        return 1;
    }
    if (requireRecording && !serverApp.recording()) {
        sLog_Error("Recording required but the recorder did not start; exiting for retry");
        return 75;
    }

    sLog_App("Sentinel Server running. Press Ctrl+C to stop.");
    return app.exec();
}

