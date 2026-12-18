include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
add_executable(test_roller test_roller.cpp test_fallback_minutes.cpp test_trade_seed.cpp test_journal_catalog.cpp test_fanout_packet_buffer.cpp)
target_link_libraries(test_roller PRIVATE sentinel_core capture_legacy_v2_fixture GTest::gtest_main Qt6::Core)
add_test(NAME RollerTests COMMAND test_roller)
set_tests_properties(RollerTests PROPERTIES LABELS "roller" TIMEOUT 120)
set_property(TEST RollerTests APPEND PROPERTY ENVIRONMENT "ROLLER_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}")
add_executable(test_shadow_roller test_shadow.cpp
    ../../apps/sentinel-server/SentinelServerApp.cpp
    ../../apps/sentinel-server/SentinelServerApp.hpp)
target_link_libraries(test_shadow_roller PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME ShadowRollerTests COMMAND test_shadow_roller --gtest_filter=-ShadowOracle.*)
sentinel_test_resources(ShadowRollerTests TARGET test_shadow_roller RESOURCES server socket)
set_tests_properties(ShadowRollerTests PROPERTIES LABELS "roller" TIMEOUT 300)
# Oracle replay uses only temporary journal files; keep it runnable without the
# local sockets required by the shadow-worker fixture.
add_test(NAME ShadowOracleTests COMMAND test_shadow_roller --gtest_filter=ShadowOracle.*)
# none: the oracle replay uses temporary journal files only, no server or socket.
sentinel_test_resources(ShadowOracleTests TARGET test_shadow_roller RESOURCES none)
set_tests_properties(ShadowOracleTests PROPERTIES LABELS "roller" TIMEOUT 120)

add_executable(test_roller_corrupt_blocks test_corrupt_blocks.cpp)
target_link_libraries(test_roller_corrupt_blocks PRIVATE sentinel_core GTest::gtest_main Qt6::Core Qt6::Network)
add_test(NAME RollerCorruptBlockTests COMMAND test_roller_corrupt_blocks)
sentinel_test_resources(RollerCorruptBlockTests TARGET test_roller_corrupt_blocks RESOURCES server socket)
set_tests_properties(RollerCorruptBlockTests PROPERTIES LABELS "roller" TIMEOUT 300)

add_executable(test_journal_anchors test_anchors.cpp)
target_link_libraries(test_journal_anchors PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME JournalAnchorTests COMMAND test_journal_anchors)
set_tests_properties(JournalAnchorTests PROPERTIES LABELS "roller" TIMEOUT 180)

add_executable(test_candle_restore test_candle_restore.cpp)
target_link_libraries(test_candle_restore PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME CandleRestoreTests COMMAND test_candle_restore)
set_tests_properties(CandleRestoreTests PROPERTIES LABELS "roller" TIMEOUT 120)
set_property(TEST CandleRestoreTests APPEND PROPERTY ENVIRONMENT "ROLLER_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}")

add_executable(candle_restore_bench candle_restore_bench.cpp)
target_link_libraries(candle_restore_bench PRIVATE sentinel_core Qt6::Core)

# Retained heap of JournalReader catalogs over a real journal root (read-only; not a ctest).
add_executable(journal_catalog_memory_bench journal_catalog_memory_bench.cpp)
target_link_libraries(journal_catalog_memory_bench PRIVATE sentinel_core Qt6::Core)

# Startup cost of the candle rebuild in the production graph (scratch copies only; not a ctest).
add_executable(candle_startup_bench candle_startup_bench.cpp
    ../../apps/sentinel-server/SentinelServerApp.cpp
    ../../apps/sentinel-server/SentinelServerApp.hpp)
target_link_libraries(candle_startup_bench PRIVATE sentinel_core Qt6::Core Qt6::Network)

# Read-only incident replay; run explicitly with a scratch report path, never in ctest.
add_executable(one_sided_replay one_sided_replay.cpp)
target_link_libraries(one_sided_replay PRIVATE sentinel_core Qt6::Core)

add_executable(test_coinbase_feed_state test_coinbase_feed_state.cpp)
target_link_libraries(test_coinbase_feed_state PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME CoinbaseFeedStateTests COMMAND test_coinbase_feed_state)
set_tests_properties(CoinbaseFeedStateTests PROPERTIES LABELS "roller" TIMEOUT 120)

add_executable(test_sequence_continuity test_sequence_continuity.cpp AnchorResumeCheck.cpp)
target_link_libraries(test_sequence_continuity PRIVATE sentinel_core capture_legacy_v2_fixture GTest::gtest_main Qt6::Core)
add_test(NAME SequenceContinuityTests COMMAND test_sequence_continuity)
set_tests_properties(SequenceContinuityTests PROPERTIES LABELS "roller;capture" TIMEOUT 120)

# The byte gate's anchor check on real days (scripts/dev/roll-byte-compare.py; read-only, not a ctest).
add_executable(anchor_resume_check anchor_resume_check.cpp AnchorResumeCheck.cpp)
target_link_libraries(anchor_resume_check PRIVATE sentinel_core Qt6::Core)

add_executable(test_kalshi_feed test_kalshi_feed.cpp)
target_link_libraries(test_kalshi_feed PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME KalshiFeedTests COMMAND test_kalshi_feed)
set_tests_properties(KalshiFeedTests PROPERTIES LABELS "roller" TIMEOUT 120)

add_executable(test_kalshi_roll test_kalshi_roll.cpp test_kalshi_roll_recovery.cpp test_kalshi_roll_tail.cpp test_coinbase_roll_bytes.cpp)
target_link_libraries(test_kalshi_roll PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME KalshiRollTests COMMAND test_kalshi_roll)
set_tests_properties(KalshiRollTests PROPERTIES LABELS "roller" TIMEOUT 180)

sentinel_test_paths()
