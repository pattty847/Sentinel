include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)

# Find Qt components needed for tests
find_package(Qt6 REQUIRED COMPONENTS Core Test)

add_executable(test_live_order_book test_live_order_book.cpp)
target_include_directories(test_live_order_book PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_live_order_book PRIVATE sentinel_core GTest::gtest_main)
add_test(NAME LiveOrderBookTests COMMAND test_live_order_book)
set_tests_properties(LiveOrderBookTests PROPERTIES LABELS "marketdata")

# Test Target: test_message_dispatcher
add_executable(test_message_dispatcher test_message_dispatcher.cpp)
target_include_directories(test_message_dispatcher PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/tests
)
target_link_libraries(test_message_dispatcher PRIVATE
    sentinel_core
    GTest::gtest_main
    nlohmann_json::nlohmann_json
    Qt6::Core
)
add_test(NAME MessageDispatcherTests COMMAND test_message_dispatcher)
set_tests_properties(MessageDispatcherTests PROPERTIES LABELS "marketdata")

# Test Target: test_subscription_manager
add_executable(test_subscription_manager test_subscription_manager.cpp)
target_include_directories(test_subscription_manager PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/tests
)
target_link_libraries(test_subscription_manager PRIVATE
    sentinel_core
    GTest::gtest_main
    nlohmann_json::nlohmann_json
    Qt6::Core
)
add_test(NAME SubscriptionManagerTests COMMAND test_subscription_manager)
set_tests_properties(SubscriptionManagerTests PROPERTIES LABELS "marketdata")

# Test Target: test_protocol_validation
add_executable(test_protocol_validation test_protocol_validation.cpp)
target_include_directories(test_protocol_validation PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/tests
)
target_link_libraries(test_protocol_validation PRIVATE
    GTest::gtest_main
    nlohmann_json::nlohmann_json
)
add_test(NAME ProtocolValidationTests COMMAND test_protocol_validation)
set_tests_properties(ProtocolValidationTests PROPERTIES LABELS "marketdata")

# Test Target: test_sentinel_stream_client_parse_helpers
add_executable(test_sentinel_stream_client_parse_helpers test_sentinel_stream_client_parse_helpers.cpp)
target_include_directories(test_sentinel_stream_client_parse_helpers PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/tests
)
target_link_libraries(test_sentinel_stream_client_parse_helpers PRIVATE
    sentinel_core
    GTest::gtest_main
    nlohmann_json::nlohmann_json
    Qt6::Core
)
add_test(NAME SentinelStreamClientParseHelperTests COMMAND test_sentinel_stream_client_parse_helpers)
set_tests_properties(SentinelStreamClientParseHelperTests PROPERTIES LABELS "marketdata")


add_executable(test_coinbase_rest_deadline test_coinbase_rest_deadline.cpp)
target_include_directories(test_coinbase_rest_deadline PRIVATE ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_coinbase_rest_deadline PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME CoinbaseRestDeadlineTests COMMAND test_coinbase_rest_deadline)
sentinel_test_resources(CoinbaseRestDeadlineTests TARGET test_coinbase_rest_deadline RESOURCES socket)
set_tests_properties(CoinbaseRestDeadlineTests PROPERTIES LABELS "marketdata" TIMEOUT 15)

# Custom target to run all marketdata tests
add_custom_target(marketdata_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure -L marketdata
    DEPENDS
        test_message_dispatcher
        test_subscription_manager
        test_protocol_validation
        test_sentinel_stream_client_parse_helpers
        test_recording_history_wire
        test_coinbase_rest_deadline
        test_live_order_book
    COMMENT "Running market data refactor tests"
)

message(STATUS "Marketdata tests configured (3 test suites)")

add_executable(test_sentinel_stream_client_write test_sentinel_stream_client_write.cpp)
target_link_libraries(test_sentinel_stream_client_write PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Test)
add_test(NAME SentinelStreamClientWriteTests COMMAND test_sentinel_stream_client_write)
sentinel_test_resources(SentinelStreamClientWriteTests TARGET test_sentinel_stream_client_write RESOURCES socket)
set_tests_properties(SentinelStreamClientWriteTests PROPERTIES LABELS "marketdata" TIMEOUT 30)
add_dependencies(marketdata_tests test_sentinel_stream_client_write)

add_executable(test_market_data_engine_reconnect test_market_data_engine_reconnect.cpp)
target_link_libraries(test_market_data_engine_reconnect PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME MarketDataEngineReconnectTests COMMAND test_market_data_engine_reconnect)
set_tests_properties(MarketDataEngineReconnectTests PROPERTIES LABELS "marketdata" TIMEOUT 30)
add_dependencies(marketdata_tests test_market_data_engine_reconnect)

add_executable(test_market_data_engine_sequence test_market_data_engine_sequence.cpp)
target_link_libraries(test_market_data_engine_sequence PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME MarketDataEngineSequenceTests COMMAND test_market_data_engine_sequence)
set_tests_properties(MarketDataEngineSequenceTests PROPERTIES LABELS "marketdata" TIMEOUT 60)
add_dependencies(marketdata_tests test_market_data_engine_sequence)

add_executable(test_market_data_engine_connect_timeout test_market_data_engine_connect_timeout.cpp)
target_link_libraries(test_market_data_engine_connect_timeout PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME MarketDataEngineConnectTimeoutTests COMMAND test_market_data_engine_connect_timeout)
sentinel_test_resources(MarketDataEngineConnectTimeoutTests TARGET test_market_data_engine_connect_timeout RESOURCES socket)
set_tests_properties(MarketDataEngineConnectTimeoutTests PROPERTIES LABELS "marketdata" TIMEOUT 60)
add_dependencies(marketdata_tests test_market_data_engine_connect_timeout)

add_executable(test_book_analytics test_book_analytics.cpp test_book_analytics_allocation.cpp)
target_link_libraries(test_book_analytics PRIVATE sentinel_book_analytics GTest::gtest_main)
set_target_properties(test_book_analytics PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
add_test(NAME BookAnalyticsTests COMMAND test_book_analytics)
set_tests_properties(BookAnalyticsTests PROPERTIES LABELS "marketdata")
add_dependencies(marketdata_tests test_book_analytics)

add_executable(test_lean_gauge test_lean_gauge.cpp)
target_link_libraries(test_lean_gauge PRIVATE sentinel_book_analytics GTest::gtest_main)
set_target_properties(test_lean_gauge PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
add_test(NAME LeanGaugeTests COMMAND test_lean_gauge)
set_tests_properties(LeanGaugeTests PROPERTIES LABELS "marketdata")

add_executable(test_flow_wire_client test_flow_wire_client.cpp)
target_link_libraries(test_flow_wire_client PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME FlowWireClientTests COMMAND test_flow_wire_client)
set_tests_properties(FlowWireClientTests PROPERTIES LABELS "marketdata" TIMEOUT 30)

sentinel_test_paths()
