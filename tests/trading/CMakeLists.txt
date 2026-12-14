include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
# Trading core tests
add_executable(test_trading_core
    test_trading_core.cpp
)

# Algo + limit fill tests
add_executable(test_algo_trading
    test_algo_trading.cpp
)

add_executable(test_backtest_core
    test_backtest_core.cpp
)

target_include_directories(test_trading_core PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)

target_link_libraries(test_trading_core PRIVATE
    sentinel_core
    GTest::gtest_main
)

add_test(NAME TradingCoreTests COMMAND test_trading_core)
set_tests_properties(TradingCoreTests PROPERTIES LABELS "trading")

target_include_directories(test_algo_trading PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)

target_link_libraries(test_algo_trading PRIVATE
    sentinel_core
    GTest::gtest_main
)

add_test(NAME AlgoTradingTests COMMAND test_algo_trading)
set_tests_properties(AlgoTradingTests PROPERTIES LABELS "trading")

target_include_directories(test_backtest_core PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
)

target_link_libraries(test_backtest_core PRIVATE
    Qt6::Core
    sentinel_core
    GTest::gtest_main
)

add_test(NAME BacktestCoreTests COMMAND test_backtest_core)
sentinel_test_resources(BacktestCoreTests TARGET test_backtest_core RESOURCES server)
set_tests_properties(BacktestCoreTests PROPERTIES LABELS "trading")

add_dependencies(test_backtest_core sentinel_backtest)
set_property(TEST BacktestCoreTests APPEND PROPERTY ENVIRONMENT "BACKTEST_CLI=$<TARGET_FILE:sentinel_backtest>")

# Trading snapshot wire, overlay order lines and the On-algo-stop policy (Qt-free)
add_executable(test_trading_snapshot
    test_trading_snapshot.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/AlgoOrderSpans.cpp
)
target_include_directories(test_trading_snapshot PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/core
    ${CMAKE_SOURCE_DIR}/libs/gui
)
target_link_libraries(test_trading_snapshot PRIVATE
    sentinel_core
    GTest::gtest_main
)
add_test(NAME TradingSnapshotTests COMMAND test_trading_snapshot)
set_tests_properties(TradingSnapshotTests PROPERTIES LABELS "trading")

sentinel_test_paths()
