include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
find_package(Qt6 REQUIRED COMPONENTS Core)

# Many test translation units include StreamSession.hpp via a fixture.
# Give new targets the same two slots as its production object by default.
if(SENTINEL_STREAM_COMPILE_POOL)
    set(servermodel_regular_compile_pool "${CMAKE_JOB_POOL_COMPILE}")
    set(CMAKE_JOB_POOL_COMPILE "${SENTINEL_STREAM_COMPILE_POOL}")
endif()

add_executable(test_timeframe_aggregator test_timeframe_aggregator.cpp)
target_include_directories(test_timeframe_aggregator PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_timeframe_aggregator PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME TimeframeAggregatorTests COMMAND test_timeframe_aggregator)
set_tests_properties(TimeframeAggregatorTests PROPERTIES LABELS "servermodel")

add_executable(test_crc32 test_crc32.cpp)
target_include_directories(test_crc32 PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/tests
)
target_link_libraries(test_crc32 PRIVATE
    sentinel_core
    GTest::gtest_main
    Qt6::Core
)
add_test(NAME Crc32Tests COMMAND test_crc32)
set_tests_properties(Crc32Tests PROPERTIES LABELS "servermodel")

add_custom_target(servermodel_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure -L servermodel
    DEPENDS test_timeframe_aggregator test_crc32
    COMMENT "Running servermodel persistence tests"
)

add_executable(test_recording_codec test_recording_codec.cpp)
target_include_directories(test_recording_codec PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_recording_codec PRIVATE GTest::gtest_main)
add_test(NAME RecordingCodecTests COMMAND test_recording_codec)

foreach(name IN ITEMS book_recorder hmc2_store)
    add_executable(test_${name} test_${name}.cpp)
    target_include_directories(test_${name} PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
    target_link_libraries(test_${name} PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
    if(name STREQUAL "book_recorder")
        set(suite BookRecorderTests)
    else()
        set(suite Hmc2StoreTests)
    endif()
    add_test(NAME ${suite} COMMAND test_${name})
    set_tests_properties(${suite} PROPERTIES LABELS "servermodel")
    add_dependencies(servermodel_tests test_${name})
endforeach()
add_dependencies(servermodel_tests test_recording_codec)
set_tests_properties(RecordingCodecTests PROPERTIES LABELS "servermodel")

# Corruption fixtures construct/recompress raw HMC2 frames independently.
find_package(zstd CONFIG REQUIRED)
target_link_libraries(test_hmc2_store PRIVATE
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)

# Inspection tool for recording v2 files (not a test).
add_executable(hmc2_dump hmc2_dump.cpp)
target_include_directories(hmc2_dump PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(hmc2_dump PRIVATE sentinel_core)

add_executable(test_heatmap_model test_heatmap_model.cpp)
target_include_directories(test_heatmap_model PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_model PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME HeatmapModelTests COMMAND test_heatmap_model)
set_tests_properties(HeatmapModelTests PROPERTIES LABELS "servermodel;heatmap")
add_dependencies(servermodel_tests test_heatmap_model)

add_executable(test_heatmap_tick_policy test_heatmap_tick_policy.cpp)
target_include_directories(test_heatmap_tick_policy PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_tick_policy PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME HeatmapTickPolicyTests COMMAND test_heatmap_tick_policy)
set_tests_properties(HeatmapTickPolicyTests PROPERTIES LABELS "servermodel;heatmap")
add_dependencies(servermodel_tests test_heatmap_tick_policy)

add_executable(test_live_book_tick test_live_book_tick.cpp)
target_include_directories(test_live_book_tick PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_live_book_tick PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME LiveBookTickTests COMMAND test_live_book_tick)
set_tests_properties(LiveBookTickTests PROPERTIES LABELS "servermodel;marketdata")
add_dependencies(servermodel_tests test_live_book_tick)

add_executable(test_heatmap_tiles test_heatmap_tiles.cpp)
target_include_directories(test_heatmap_tiles PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_tiles PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME HeatmapTileTests COMMAND test_heatmap_tiles)
set_tests_properties(HeatmapTileTests PROPERTIES LABELS "servermodel;heatmap")
add_dependencies(servermodel_tests test_heatmap_tiles)

add_executable(test_recording_chunks test_recording_chunks.cpp)
target_include_directories(test_recording_chunks PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_recording_chunks PRIVATE sentinel_core GTest::gtest_main Qt6::Core
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)
add_test(NAME RecordingChunkTests COMMAND test_recording_chunks)
set_tests_properties(RecordingChunkTests PROPERTIES LABELS "servermodel;heatmap")
add_dependencies(servermodel_tests test_recording_chunks)

# Seal authority with a real journal, roller, HMC2 minutes and rollups.
add_executable(test_chunk_seal_authority test_chunk_seal_authority.cpp)
target_include_directories(test_chunk_seal_authority PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chunk_seal_authority PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME ChunkSealAuthorityTests COMMAND test_chunk_seal_authority)
set_tests_properties(ChunkSealAuthorityTests PROPERTIES LABELS "servermodel;heatmap" TIMEOUT 120)
add_dependencies(servermodel_tests test_chunk_seal_authority)

add_executable(test_recording_page test_recording_page.cpp)
target_include_directories(test_recording_page PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_recording_page PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME RecordingPageTests COMMAND test_recording_page)
set_tests_properties(RecordingPageTests PROPERTIES LABELS "servermodel")
add_dependencies(servermodel_tests test_recording_page)
# Restart upgrade fixture independently constructs schema-3 hour frames.
target_link_libraries(test_book_recorder PRIVATE
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)

# Suites that start and stop a real SentinelStreamServer carry a TIMEOUT (about 10x
# their normal runtime, at least 60 s): a broken restart must fail the run, not hang it (FM-202).
add_executable(test_recording_live test_recording_live.cpp)
target_include_directories(test_recording_live PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_recording_live PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME RecordingLiveTests COMMAND test_recording_live)
set_tests_properties(RecordingLiveTests PROPERTIES LABELS "servermodel" TIMEOUT 60)
add_dependencies(servermodel_tests test_recording_live)

# Controlled S4 cost measurement (not a timing-sensitive CTest assertion).

add_executable(test_recording_server_stop test_recording_server_stop.cpp)
target_include_directories(test_recording_server_stop PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_recording_server_stop PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME RecordingServerStopTests COMMAND test_recording_server_stop)
sentinel_test_resources(RecordingServerStopTests TARGET test_recording_server_stop RESOURCES server socket)
set_tests_properties(RecordingServerStopTests PROPERTIES LABELS "servermodel" TIMEOUT 120)
add_dependencies(servermodel_tests test_recording_server_stop)

add_executable(test_heatmap_chunk_wire test_heatmap_chunk_wire.cpp)
target_include_directories(test_heatmap_chunk_wire PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_chunk_wire PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME HeatmapChunkWireTests COMMAND test_heatmap_chunk_wire)
sentinel_test_resources(HeatmapChunkWireTests TARGET test_heatmap_chunk_wire RESOURCES server socket)
set_tests_properties(HeatmapChunkWireTests PROPERTIES LABELS "servermodel;heatmap" TIMEOUT 180)
add_dependencies(servermodel_tests test_heatmap_chunk_wire)

add_executable(test_price_ladder test_price_ladder.cpp)
target_include_directories(test_price_ladder PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_price_ladder PRIVATE GTest::gtest_main)
add_test(NAME PriceLadderTests COMMAND test_price_ladder)
add_dependencies(servermodel_tests test_price_ladder)

add_executable(test_chunk_fetcher test_chunk_fetcher.cpp)
target_include_directories(test_chunk_fetcher PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chunk_fetcher PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME ChunkFetcherTests COMMAND test_chunk_fetcher)
set_tests_properties(ChunkFetcherTests PROPERTIES LABELS "servermodel;heatmap" TIMEOUT 30)
add_dependencies(servermodel_tests test_chunk_fetcher)

add_executable(test_heatmap_span_planner test_heatmap_span_planner.cpp)
target_link_libraries(test_heatmap_span_planner PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME HeatmapSpanPlannerTests COMMAND test_heatmap_span_planner)
set_tests_properties(HeatmapSpanPlannerTests PROPERTIES LABELS "servermodel;heatmap")
add_dependencies(servermodel_tests test_heatmap_span_planner)

# /metrics wiring of ServerDataModel over the real HTTP route; records into a temp dir.
find_package(Qt6 REQUIRED COMPONENTS Network)
add_executable(test_server_metrics test_server_metrics.cpp)
target_include_directories(test_server_metrics PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_server_metrics PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME ServerMetricsTests COMMAND test_server_metrics)
sentinel_test_resources(ServerMetricsTests TARGET test_server_metrics RESOURCES socket)
set_tests_properties(ServerMetricsTests PROPERTIES LABELS "servermodel" TIMEOUT 60)
add_dependencies(servermodel_tests test_server_metrics)

add_executable(test_server_feed_admission test_server_feed_admission.cpp)
target_include_directories(test_server_feed_admission PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_server_feed_admission PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME ServerFeedAdmissionTests COMMAND test_server_feed_admission)
sentinel_test_resources(ServerFeedAdmissionTests TARGET test_server_feed_admission RESOURCES server)
set_tests_properties(ServerFeedAdmissionTests PROPERTIES LABELS "servermodel" TIMEOUT 60)
add_dependencies(servermodel_tests test_server_feed_admission)

# Exercise the real process entry point with isolated config, logs and recording storage.
add_executable(test_server_startup test_server_startup.cpp)
target_link_libraries(test_server_startup PRIVATE GTest::gtest_main Qt6::Core Qt6::Network)
add_dependencies(test_server_startup sentinel_server)
add_test(NAME ServerStartupTests COMMAND test_server_startup)
sentinel_test_resources(ServerStartupTests TARGET test_server_startup RESOURCES server socket)
set_tests_properties(ServerStartupTests PROPERTIES LABELS "servermodel" TIMEOUT 45)
set_property(TEST ServerStartupTests APPEND PROPERTY ENVIRONMENT "SENTINEL_SERVER_BINARY=$<TARGET_FILE:sentinel_server>")
add_dependencies(servermodel_tests test_server_startup)

add_executable(test_candle_history test_candle_history.cpp)
target_include_directories(test_candle_history PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_candle_history PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME CandleHistoryCacheTests COMMAND test_candle_history)
set_tests_properties(CandleHistoryCacheTests PROPERTIES LABELS "servermodel" TIMEOUT 15)
add_dependencies(servermodel_tests test_candle_history)

add_executable(test_candle_wire test_candle_wire.cpp)
target_include_directories(test_candle_wire PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_candle_wire PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME CandleWireTests COMMAND test_candle_wire --gtest_filter=-*Limit*:CandleWireLimits.*)
sentinel_test_resources(CandleWireTests TARGET test_candle_wire RESOURCES server socket)
set_tests_properties(CandleWireTests PROPERTIES LABELS "servermodel" TIMEOUT 30)
add_test(NAME CandleModelEventLimitTests COMMAND test_candle_wire --gtest_filter=CandleWire.ModelEventLimitClosesOn2049thPost)
sentinel_test_resources(CandleModelEventLimitTests TARGET test_candle_wire RESOURCES server socket)
add_test(NAME CandleWriteByteLimitTests COMMAND test_candle_wire --gtest_filter=CandleWireLimits.*)
sentinel_test_resources(CandleWriteByteLimitTests TARGET test_candle_wire RESOURCES server socket)
set_tests_properties(CandleModelEventLimitTests CandleWriteByteLimitTests PROPERTIES LABELS "servermodel" TIMEOUT 10)
add_dependencies(servermodel_tests test_candle_wire)

add_executable(test_candle_characterization test_candle_characterization.cpp)
target_include_directories(test_candle_characterization PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_candle_characterization PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME CandleCharacterizationTests COMMAND test_candle_characterization)
set_tests_properties(CandleCharacterizationTests PROPERTIES LABELS "servermodel" TIMEOUT 30)
add_dependencies(servermodel_tests test_candle_characterization)

add_executable(test_stream_message_table test_stream_message_table.cpp)
target_include_directories(test_stream_message_table PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_stream_message_table PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME StreamMessageTableTests COMMAND test_stream_message_table)
set_tests_properties(StreamMessageTableTests PROPERTIES LABELS "servermodel" TIMEOUT 30)
add_dependencies(servermodel_tests test_stream_message_table)

add_executable(test_stream_offload_cancel test_stream_offload_cancel.cpp)
target_include_directories(test_stream_offload_cancel PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_stream_offload_cancel PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME StreamOffloadCancelTests COMMAND test_stream_offload_cancel)
set_tests_properties(StreamOffloadCancelTests PROPERTIES LABELS "servermodel" TIMEOUT 45)
add_dependencies(servermodel_tests test_stream_offload_cancel)

# Isolated synthetic server and opt-in cost measurement; never registered with ctest.
add_executable(candle_fixture_server candle_fixture_server.cpp)
target_include_directories(candle_fixture_server PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(candle_fixture_server PRIVATE sentinel_core Qt6::Core Qt6::Network)
add_test(NAME CandleFixtureIsolationGuards COMMAND candle_fixture_server --self-test)
set_tests_properties(CandleFixtureIsolationGuards PROPERTIES LABELS "servermodel" TIMEOUT 5)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME StreamScenarioHarnessGuards
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stream_scenario_harness.py self-test)
set_tests_properties(StreamScenarioHarnessGuards PROPERTIES LABELS "servermodel" TIMEOUT 5)

add_executable(test_rollup_store test_rollup_store.cpp)
target_include_directories(test_rollup_store PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_rollup_store PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME RollupStoreTests COMMAND test_rollup_store)
add_dependencies(servermodel_tests test_rollup_store)

# Offline real-data check of stored rollup levels (build, oracle, serving cost);
# not a ctest: it reads a recorded HMC2 tree given on the command line.
if(NOT WIN32) # getrusage
    add_executable(rollup_levels_check rollup_levels_check.cpp)
    target_include_directories(rollup_levels_check PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
    target_link_libraries(rollup_levels_check PRIVATE sentinel_core nlohmann_json::nlohmann_json)
endif()

add_executable(test_flow_live test_flow_live.cpp)
target_include_directories(test_flow_live PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_flow_live PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME FlowLiveTests COMMAND test_flow_live)
set_tests_properties(FlowLiveTests PROPERTIES LABELS "servermodel;flow" TIMEOUT 30)
add_dependencies(servermodel_tests test_flow_live)
add_executable(test_flow_store test_flow_store.cpp test_flow_store_minors.cpp)
target_include_directories(test_flow_store PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_flow_store PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME FlowStoreTests COMMAND test_flow_store)
set_tests_properties(FlowStoreTests PROPERTIES LABELS "servermodel" TIMEOUT 30)
add_dependencies(servermodel_tests test_flow_store)

add_executable(test_flow_history test_flow_history.cpp)
target_include_directories(test_flow_history PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_flow_history PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME FlowHistoryTests COMMAND test_flow_history)
set_tests_properties(FlowHistoryTests PROPERTIES LABELS "servermodel;flow" TIMEOUT 30)
add_dependencies(servermodel_tests test_flow_history)

add_executable(test_trade_history test_trade_history.cpp)
target_include_directories(test_trade_history PRIVATE ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_trade_history PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME TradeHistoryTests COMMAND test_trade_history)
set_tests_properties(TradeHistoryTests PROPERTIES LABELS "servermodel;trade" TIMEOUT 30)
add_dependencies(servermodel_tests test_trade_history)

add_executable(test_flow_store_lag test_flow_store_lag.cpp)
set_target_properties(test_flow_store_lag PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_flow_store_lag PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_flow_store_lag PRIVATE GTest::gtest_main)
add_test(NAME FlowStoreLagTests COMMAND test_flow_store_lag)
set_tests_properties(FlowStoreLagTests PROPERTIES LABELS "servermodel;flow")
add_dependencies(servermodel_tests test_flow_store_lag)

add_executable(test_trading_snapshot_wire test_trading_snapshot_wire.cpp)
target_include_directories(test_trading_snapshot_wire PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_trading_snapshot_wire PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME TradingSnapshotWireTests COMMAND test_trading_snapshot_wire)
sentinel_test_resources(TradingSnapshotWireTests TARGET test_trading_snapshot_wire RESOURCES server socket)
set_tests_properties(TradingSnapshotWireTests PROPERTIES LABELS "servermodel;trading" TIMEOUT 60)
add_dependencies(servermodel_tests test_trading_snapshot_wire)

add_executable(test_flow_chunk_store test_flow_chunk_store.cpp)
target_include_directories(test_flow_chunk_store PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_flow_chunk_store PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME FlowChunkStoreTests COMMAND test_flow_chunk_store)
set_tests_properties(FlowChunkStoreTests PROPERTIES LABELS "servermodel;flow" TIMEOUT 120)
add_dependencies(servermodel_tests test_flow_chunk_store)
set_property(TEST FlowChunkStoreTests APPEND PROPERTY ENVIRONMENT "FLOW_CHUNK_DIFF_EXE=$<TARGET_FILE:flow_chunk_diff>")
add_dependencies(test_flow_chunk_store flow_chunk_diff)

add_executable(test_flow_chunk_wire test_flow_chunk_wire.cpp)
target_include_directories(test_flow_chunk_wire PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_flow_chunk_wire PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME FlowChunkWireTests COMMAND test_flow_chunk_wire)
sentinel_test_resources(FlowChunkWireTests TARGET test_flow_chunk_wire RESOURCES server)
set_tests_properties(FlowChunkWireTests PROPERTIES LABELS "servermodel;flow" TIMEOUT 120)
add_dependencies(servermodel_tests test_flow_chunk_wire)

add_executable(test_trading_broadcast_wire test_trading_broadcast_wire.cpp)
target_include_directories(test_trading_broadcast_wire PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_trading_broadcast_wire PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME TradingBroadcastWireTests COMMAND test_trading_broadcast_wire)
set_tests_properties(TradingBroadcastWireTests PROPERTIES LABELS "servermodel;trading" TIMEOUT 30)
add_dependencies(servermodel_tests test_trading_broadcast_wire)

add_executable(test_history_pools test_history_pools.cpp)
target_include_directories(test_history_pools PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_history_pools PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME HistoryPoolTests COMMAND test_history_pools)
set_tests_properties(HistoryPoolTests PROPERTIES LABELS "servermodel" TIMEOUT 60)
add_dependencies(servermodel_tests test_history_pools)

# These targets do not include the private Session declaration. Leave their objects
# eligible for the remaining workers in a mixed build.
if(SENTINEL_STREAM_COMPILE_POOL)
    set_property(TARGET
        test_timeframe_aggregator test_crc32 test_recording_codec
        test_book_recorder test_hmc2_store hmc2_dump test_heatmap_model test_heatmap_tick_policy
        test_live_book_tick test_heatmap_tiles test_recording_chunks test_recording_page
        test_recording_live test_price_ladder test_chunk_fetcher test_heatmap_span_planner
        test_server_metrics test_server_startup test_candle_history test_rollup_store
        rollup_levels_check test_flow_store test_flow_store_lag test_flow_chunk_store
        test_trading_broadcast_wire PROPERTY JOB_POOL_COMPILE "${servermodel_regular_compile_pool}")
endif()

sentinel_test_paths()
