# Keep the offline reader independent of sentinel_core and the served binaries.
add_library(sentinel_hl STATIC
    ../../libs/core/hl/Pipe.cpp
    ../../libs/core/hl/L4Reducer.cpp)
target_include_directories(sentinel_hl PUBLIC ../../libs/core)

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
