add_executable(hl_pipe_check pipe_check.cpp)
target_link_libraries(hl_pipe_check PRIVATE sentinel_hl Qt6::Core)

add_executable(test_hl test_hl.cpp)
target_link_libraries(test_hl PRIVATE sentinel_hl GTest::gtest_main)
add_test(NAME HlPipeTests COMMAND test_hl --gtest_filter=Pipe.*)
add_test(NAME HlReducerTests COMMAND test_hl --gtest_filter=Reducer.*)
set_tests_properties(HlPipeTests HlReducerTests PROPERTIES LABELS "core")

add_test(NAME HlTraceTests COMMAND hl_pipe_check --check-trace)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME HlMutationTargets COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/hl_mutations.py --check)
set_tests_properties(HlTraceTests HlMutationTargets PROPERTIES LABELS "core")

add_executable(test_hl_delivery test_delivery.cpp)
target_link_libraries(test_hl_delivery PRIVATE sentinel_hl sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME HlDeliveryTests COMMAND test_hl_delivery)
add_test(NAME HlDeliveryMutationTargets COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/delivery_mutations.py --check)
set_tests_properties(HlDeliveryTests HlDeliveryMutationTargets PROPERTIES LABELS "core;roller")

add_executable(test_hl_roll test_roll.cpp)
target_link_libraries(test_hl_roll PRIVATE sentinel_hl_roll GTest::gtest)
add_test(NAME HlRollTests COMMAND test_hl_roll)
set_tests_properties(HlRollTests PROPERTIES LABELS "core;roller" TIMEOUT 120
    ENVIRONMENT "HL_TEST_PYTHON=${Python3_EXECUTABLE};PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/fixture")

# Run the same CLI and direct coverage reader as the optional real archive check.
add_executable(hl_roll_coverage roll_coverage.cpp)
target_link_libraries(hl_roll_coverage PRIVATE sentinel_hl sentinel_core Qt6::Core)
add_dependencies(hl_roll_coverage hl-roll)
add_test(NAME HlRollCliTests COMMAND hl_roll_coverage --fixture
    ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/real_roll.py
    $<TARGET_FILE:hl-roll> ${CMAKE_CURRENT_SOURCE_DIR}/fixture/hl/__init__.py
    ${CMAKE_CURRENT_SOURCE_DIR}/fixture/hl/pipe.py)
set_tests_properties(HlRollCliTests PROPERTIES LABELS "core;roller" TIMEOUT 60)
