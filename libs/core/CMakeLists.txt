project(sentinel_core)

add_subdirectory(marketdata/analytics)
add_subdirectory(profile)

add_library(sentinel_core
    flow/FlowChunkCache.cpp
    flow/FlowChunkPlan.cpp
    flow/FlowChunkFetcher.cpp
    flow/FlowChunkFetcher.hpp
    flow/FlowChunkClient.cpp
    flow/FlowChunkView.cpp
    protocol/ChunkClientWire.cpp
    protocol/ChunkClientTransport.cpp
    protocol/ChunkClientTransport.hpp
    protocol/SentinelStreamClientChunks.cpp
    flow/FlowChunkCodec.cpp
    flow/FlowChunkDecode.cpp
    flow/FlowDayFile.cpp
    flow/ExecutionEvent.cpp
    flow/ExecutionEventBuilder.cpp
    flow/ExecutionEventCodec.cpp
    flow/FlowEpoch.cpp
    flow/FlowBar.hpp
    flow/FlowBarBuilder.hpp
    flow/FlowBarBuilder.cpp
    flow/FlowAdmission.hpp
    flow/FlowAdmission.cpp
    flow/FlowAdmissionIndex.cpp
    flow/LiveTradeCoverage.hpp
    flow/LiveTradeCoverage.cpp
    flow/TradeFill.hpp
    flow/TradeFillInternal.hpp
    flow/TradeFill.cpp
    flow/TradeFillValidation.cpp
    flow/TradeFillWorker.cpp
    flow/FlowCompose.hpp
    flow/FlowCompose.cpp
    flow/FlowScales.hpp
    flow/FlowScales.cpp
    flow/FlowCodec.hpp
    flow/FlowCodec.cpp
    roller/AnchorStore.cpp
    roller/JournalReader.cpp
    roller/JournalFeed.cpp
    roller/KalshiDecoder.cpp
    roller/JournalTradeSeed.cpp
    roller/CandleRestore.cpp
    roller/Grid.cpp
    roller/Roller.cpp
    roller/ShadowRoller.cpp
    roller/FanoutPacketBuffer.cpp
    roller/Diff.cpp
    roller/RollCli.cpp
    Cpp20Utils.hpp
    capture/RawCapture.cpp
    capture/CaptureRouting.cpp
    capture/CaptureVerifier.cpp
    capture/CaptureSession.cpp
    capture/CaptureApp.cpp
    capture/CaptureMetrics.cpp
    capture/CaptureFanout.cpp
    Version.cpp
    Version.hpp
    metrics/MetricsRegistry.cpp
    metrics/MetricsRegistry.hpp
    metrics/MetricsHttpServer.cpp
    metrics/MetricsHttpServer.hpp
    metrics/ProcessMetrics.cpp
    metrics/ProcessMetrics.hpp
    metrics/EventLoopLag.cpp
    metrics/EventLoopLag.hpp
    ConfigLoader.cpp
    ConfigLoader.hpp
    marketdata/MarketDataFeeds.cpp
    marketdata/MarketDataFeeds.hpp
    marketdata/MarketDataCoreEngine.cpp
    marketdata/MarketDataCoreEngine.hpp
    marketdata/EventCandleReducer.cpp
    marketdata/EventCandleReducer.hpp
    marketdata/ExecutionRunStore.cpp
    marketdata/ExecutionRunStore.hpp
    marketdata/ExecutionVolumeGroups.cpp
    marketdata/ExecutionVolumeGroups.hpp
    marketdata/SequenceContinuity.cpp
    marketdata/SequenceContinuity.hpp
    marketdata/auth/Authenticator.cpp
    marketdata/auth/Authenticator.hpp
    marketdata/ws/WsTransport.hpp
    marketdata/ws/BeastWsTransport.hpp
    marketdata/ws/BeastWsTransport.cpp
    marketdata/rest/RestResolver.hpp
    marketdata/rest/CoinbaseRestClient.hpp
    marketdata/rest/CoinbaseRestClient.cpp
    marketdata/model/LiveOrderBook.cpp
    SentinelLogging.cpp
    SentinelLogging.hpp
    SentinelLogSink.cpp
    SentinelLogSink.hpp
    marketdata/model/TradeData.h
    servermodel/ServerDataModel.hpp
    servermodel/ServerDataModel.cpp
    servermodel/SymbolHotData.hpp
    Crc32.hpp
    Crc32.cpp
    servermodel/BookRecorder.cpp
    servermodel/BookRecorder.hpp
    servermodel/RecorderStallMonitor.hpp
    servermodel/RecordingLive.cpp
    servermodel/RecordingLive.hpp
    servermodel/RecordingDir.hpp
    servermodel/RecordingChunks.cpp
    servermodel/RecordingChunks.hpp
    servermodel/ChunkService.cpp
    protocol/ChunkFrame.cpp
    servermodel/FlowChunkService.cpp
    servermodel/FlowChunkStore.cpp
    servermodel/FlowStore.cpp
    servermodel/FlowStore.hpp
    servermodel/RollupStore.cpp
    servermodel/RollupStore.hpp
    servermodel/ChunkService.hpp
    heatmap/SparseColumns.cpp
    heatmap/SparseColumns.hpp
    heatmap/ChunkCodec.cpp
    heatmap/ChunkCodec.hpp
    heatmap/TimeComposer.cpp
    heatmap/TimeComposer.hpp
    heatmap/NativeRows.hpp
    heatmap/BinCell.cpp
    heatmap/BinCell.hpp
    heatmap/HeatmapResolution.hpp
    heatmap/RecordingLoader.cpp
    heatmap/RecordingLoader.hpp
    heatmap/ChunkStore.cpp
    heatmap/ChunkStore.hpp
    heatmap/ChunkTransport.hpp
    heatmap/LiveEdge.cpp
    heatmap/LiveEdge.hpp
    heatmap/ChunkFetcher.cpp
    heatmap/ChunkFetcher.hpp
    heatmap/LocalChunkTransport.cpp
    heatmap/LocalChunkTransport.hpp
    protocol/SentinelStreamClientTransport.cpp
    protocol/SentinelStreamClientTransport.hpp
    heatmap/HeatmapSpanPlanner.cpp
    heatmap/HeatmapSpanPlanner.hpp
    heatmap/HeatmapTiles.cpp
    heatmap/HeatmapTiles.hpp
    servermodel/Hmc2Store.cpp
    servermodel/Hmc2Store.hpp
    servermodel/TimeframeAggregator.hpp
    servermodel/TimeframeAggregator.cpp
    protocol/SentinelStreamServer.hpp
    protocol/SentinelStreamServer.cpp
    protocol/StreamSession.hpp
    protocol/StreamSession.cpp
    protocol/StreamSessionCandles.cpp
    protocol/StreamSessionFlow.cpp
    protocol/StreamSessionHeatmap.cpp
    protocol/StreamSessionTrading.cpp
    protocol/FlowHistoryPage.hpp
    protocol/FlowHistoryPage.cpp
    protocol/TradeHistoryPage.hpp
    protocol/TradeHistoryPage.cpp
    protocol/SentinelStreamClient.hpp
    protocol/SentinelStreamClient.cpp
    protocol/SentinelStreamClientParseHelpers.hpp
    protocol/SentinelStreamClientParseHelpers.cpp
    protocol/TradeHistoryWire.hpp
    protocol/ChunkWire.hpp
    trading/TradingTypes.hpp
    trading/TradingTypes.cpp
    trading/OrderStore.hpp
    trading/OrderStore.cpp
    trading/PositionManager.hpp
    trading/PositionManager.cpp
    trading/PaperExecutionAdapter.hpp
    trading/PaperExecutionAdapter.cpp
    trading/TradingEngine.hpp
    trading/TradingEngine.cpp
    trading/IAlgo.hpp
    trading/AlgoEngine.hpp
    trading/AlgoEngine.cpp
    trading/AvendellaMM.hpp
    trading/AvendellaMM.cpp
    trading/BacktestTypes.hpp
    trading/IExecutionModel.hpp
    trading/IBacktestStrategy.hpp
    trading/MarketEventSource.hpp
    trading/MarketEventSource.cpp
    trading/TradeDrivenExecutionModel.hpp
    trading/TradeDrivenExecutionModel.cpp
    trading/SimulationBroker.hpp
    trading/SimulationBroker.cpp
    trading/ReplayEngine.hpp
    trading/ReplayEngine.cpp
    trading/AlgoBacktestAdapter.hpp
    trading/AlgoBacktestAdapter.cpp
    trading/LiveTradingSession.hpp
    trading/LiveTradingSession.cpp
    trading/TradingSnapshot.hpp
    trading/TradingSnapshot.cpp
)

if(SENTINEL_STREAM_COMPILE_POOL)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.2)
        set_property(SOURCE
            protocol/SentinelStreamServer.cpp
            protocol/StreamSession.cpp
            protocol/StreamSessionCandles.cpp
            protocol/StreamSessionFlow.cpp
            protocol/StreamSessionHeatmap.cpp
            protocol/StreamSessionTrading.cpp
            PROPERTY JOB_POOL_COMPILE "${SENTINEL_STREAM_COMPILE_POOL}")
    else()
        # Older Ninja generators can assign compile pools only to whole targets.
        # This includes every StreamSession source above.
        set_property(TARGET sentinel_core PROPERTY JOB_POOL_COMPILE "${SENTINEL_STREAM_COMPILE_POOL}")
    endif()
endif()

# Find required packages
# Network: the 127.0.0.1 /ping + /metrics listener (metrics/MetricsHttpServer). No GUI modules.
find_package(Qt6 REQUIRED COMPONENTS Core Network)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
# Dependencies found in root CMakeLists.txt via vcpkg
# - Boost (with system component)
# - nlohmann_json
# - OpenSSL
# - jwt-cpp (via FetchContent)
# - yaml-cpp

target_include_directories(sentinel_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(sentinel_core
    PUBLIC
        sentinel_book_analytics
        sentinel_profile
        Qt6::Core
        Boost::headers         # header-only components
        Boost::system          # required by beast
        OpenSSL::SSL
        OpenSSL::Crypto
        yaml-cpp::yaml-cpp
    PRIVATE
        Qt6::Network
        nlohmann_json::nlohmann_json
        jwt-cpp::jwt-cpp
        $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>
)

# Keep file:line in Qt message context for release builds too (log sink prints it).
target_compile_definitions(sentinel_core PUBLIC QT_MESSAGELOGCONTEXT)

# Windows-specific libraries for networking
if(WIN32)
    target_link_libraries(sentinel_core PRIVATE
        ws2_32
        wsock32
        mswsock
    )
endif()

# GPU acceleration support
if(SENTINEL_USE_GPU)
    target_compile_definitions(sentinel_core PRIVATE USE_SENTINEL_GPU)
endif()

# C++20 standard is set globally in root CMakeLists.txt

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# This directory builds only sentinel_core. Apple's ar + ranlib rewrites this
# archive on every relink. Package and index it in one pass on stock macOS Ninja.
string(TOUPPER "${CMAKE_BUILD_TYPE}" core_config)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_GENERATOR STREQUAL "Ninja"
   AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND NOT BUILD_SHARED_LIBS
   AND CMAKE_AR STREQUAL "/usr/bin/ar" AND CMAKE_RANLIB STREQUAL "/usr/bin/ranlib"
   AND EXISTS "/usr/bin/libtool" AND NOT DEFINED CMAKE_CXX_CREATE_STATIC_LIBRARY
   AND CMAKE_CXX_ARCHIVE_CREATE STREQUAL "<CMAKE_AR> qc <TARGET> <LINK_FLAGS> <OBJECTS>"
   AND CMAKE_CXX_ARCHIVE_FINISH STREQUAL "<CMAKE_RANLIB> <TARGET>"
   AND NOT CMAKE_STATIC_LINKER_FLAGS AND NOT CMAKE_STATIC_LINKER_FLAGS_${core_config}
   AND NOT CMAKE_INTERPROCEDURAL_OPTIMIZATION AND NOT CMAKE_INTERPROCEDURAL_OPTIMIZATION_${core_config})
    set(CMAKE_CXX_CREATE_STATIC_LIBRARY "/usr/bin/libtool -static -D -o <TARGET> <LINK_FLAGS> <OBJECTS>")
endif()
