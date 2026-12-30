include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
find_package(Qt6 REQUIRED COMPONENTS Core)

# This target deliberately has no Qt dependency, including its scripted flow input.
add_executable(test_profile_engine
    test_profile_slab.cpp test_profile_fold.cpp test_profile_statistics.cpp test_profile_levels.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/flow/FlowBarBuilder.cpp)
target_link_libraries(test_profile_engine PRIVATE sentinel_profile GTest::gtest_main)
set_target_properties(test_profile_engine PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
foreach(suite Slab Fold Statistics Levels)
    add_test(NAME Profile${suite}Tests COMMAND test_profile_engine --gtest_filter=Profile${suite}.*)
    set_tests_properties(Profile${suite}Tests PROPERTIES LABELS "core;profile")
endforeach()

add_executable(test_flow_bar test_flow_bar.cpp)
target_link_libraries(test_flow_bar PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME FlowBarTests COMMAND test_flow_bar)
set_tests_properties(FlowBarTests PROPERTIES LABELS "core")

add_executable(test_event_candle_reducer test_event_candle_reducer.cpp)
target_link_libraries(test_event_candle_reducer PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME EventCandleReducerTests COMMAND test_event_candle_reducer)
set_tests_properties(EventCandleReducerTests PROPERTIES LABELS "core;marketdata")

add_executable(test_execution_run_store test_execution_run_store.cpp)
target_link_libraries(test_execution_run_store PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME ExecutionRunStoreTests COMMAND test_execution_run_store)
set_tests_properties(ExecutionRunStoreTests PROPERTIES LABELS "core;marketdata")

add_executable(test_execution_volume_groups test_execution_volume_groups.cpp)
target_link_libraries(test_execution_volume_groups PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME ExecutionVolumeGroupTests COMMAND test_execution_volume_groups)
set_tests_properties(ExecutionVolumeGroupTests PROPERTIES LABELS "core;marketdata")

add_executable(flow_store_size_bench EXCLUDE_FROM_ALL flow_store_size_bench.cpp)
target_link_libraries(flow_store_size_bench PRIVATE sentinel_core)
add_executable(flow_history_bench EXCLUDE_FROM_ALL flow_history_bench.cpp)
find_package(zstd CONFIG REQUIRED)
target_link_libraries(flow_history_bench PRIVATE sentinel_core
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)
add_executable(test_flow_chunk test_flow_chunk.cpp)
target_link_libraries(test_flow_chunk PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME FlowChunkTests COMMAND test_flow_chunk)
set_tests_properties(FlowChunkTests PROPERTIES LABELS "core")

add_executable(test_execution_event test_execution_event.cpp)
target_link_libraries(test_execution_event PRIVATE sentinel_core GTest::gtest_main
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)
add_test(NAME ExecutionEventTests COMMAND test_execution_event)
set_tests_properties(ExecutionEventTests PROPERTIES LABELS "core")

# Test Target: test_log_throttle
add_executable(test_log_throttle test_log_throttle.cpp)
target_include_directories(test_log_throttle PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)
target_link_libraries(test_log_throttle PRIVATE
    sentinel_core
    GTest::gtest_main
    Qt6::Core
)
add_test(NAME LogThrottleTests COMMAND test_log_throttle)
set_tests_properties(LogThrottleTests PROPERTIES LABELS "core")

add_executable(test_log_string test_log_string.cpp)
target_include_directories(test_log_string PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_log_string PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME LogStringTests COMMAND test_log_string)
set_tests_properties(LogStringTests PROPERTIES LABELS "core")

# Test Target: test_log_sink (installs the process-wide message handler)
add_executable(test_log_sink test_log_sink.cpp)
target_include_directories(test_log_sink PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)
target_link_libraries(test_log_sink PRIVATE
    sentinel_core
    GTest::gtest_main
    Qt6::Core
)
add_test(NAME LogSinkTests COMMAND test_log_sink)
set_tests_properties(LogSinkTests PROPERTIES LABELS "core")

# Test Target: test_metrics_registry (registry text format + the /metrics HTTP route)
find_package(Qt6 REQUIRED COMPONENTS Network)
add_executable(test_metrics_registry test_metrics_registry.cpp)
target_include_directories(test_metrics_registry PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)
target_link_libraries(test_metrics_registry PRIVATE
    sentinel_core
    GTest::gtest_main
    Qt6::Core
    Qt6::Network
)
add_test(NAME MetricsRegistryTests COMMAND test_metrics_registry)
sentinel_test_resources(MetricsRegistryTests TARGET test_metrics_registry RESOURCES socket)
set_tests_properties(MetricsRegistryTests PROPERTIES LABELS "core")

# Test Target: test_price_display_unit (scaled display unit for tiny-priced products)
add_executable(test_price_display_unit test_price_display_unit.cpp)
target_include_directories(test_price_display_unit PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_price_display_unit PRIVATE GTest::gtest_main)
add_test(NAME PriceDisplayUnitTests COMMAND test_price_display_unit)
set_tests_properties(PriceDisplayUnitTests PROPERTIES LABELS "core")

add_executable(flow_chunk_diff EXCLUDE_FROM_ALL flow_chunk_diff.cpp)
target_link_libraries(flow_chunk_diff PRIVATE sentinel_core)

add_executable(flow_idgap_audit EXCLUDE_FROM_ALL flow_idgap_audit.cpp)
target_link_libraries(flow_idgap_audit PRIVATE sentinel_core)

add_executable(trade_fill_backfill EXCLUDE_FROM_ALL trade_fill_backfill.cpp)
target_compile_definitions(trade_fill_backfill PRIVATE SENTINEL_TRADE_FILL_TOOL)
target_link_libraries(trade_fill_backfill PRIVATE sentinel_core)

add_executable(test_trade_fill test_trade_fill.cpp trade_fill_backfill.cpp)
target_link_libraries(test_trade_fill PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME TradeFillTests COMMAND test_trade_fill)
set_tests_properties(TradeFillTests PROPERTIES LABELS "core;flow" TIMEOUT 60)

add_executable(flow_grid_check EXCLUDE_FROM_ALL flow_grid_check.cpp)
target_link_libraries(flow_grid_check PRIVATE sentinel_core)

add_executable(test_chunk_frame test_chunk_frame.cpp)
target_link_libraries(test_chunk_frame PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME ChunkFrameTests COMMAND test_chunk_frame)
set_tests_properties(ChunkFrameTests PROPERTIES LABELS "core;flow")

add_executable(test_flow_chunk_client test_flow_chunk_client.cpp)
target_link_libraries(test_flow_chunk_client PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME FlowChunkClientTests COMMAND test_flow_chunk_client)
set_tests_properties(FlowChunkClientTests PROPERTIES LABELS "core;flow" TIMEOUT 60)
