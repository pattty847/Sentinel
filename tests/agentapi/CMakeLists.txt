include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
add_executable(test_AgentApiCodec
    test_AgentApiCodec.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapSettingsStore.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/mainwindow/AgentApiCodec.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/mainwindow/AgentApiOperations.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/mainwindow/AgentApiSnapshots.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/datasources/CandleSeriesBuffer.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/chart/core/LiveVolumeMap.cpp
)
target_include_directories(test_AgentApiCodec PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui/mainwindow ${CMAKE_SOURCE_DIR}/libs/core ${CMAKE_SOURCE_DIR}/libs/gui/datasources)
target_link_libraries(test_AgentApiCodec PRIVATE GTest::gtest_main Qt6::Core sentinel_core)
add_test(NAME AgentApiCodecTests COMMAND test_AgentApiCodec)
set_tests_properties(AgentApiCodecTests PROPERTIES LABELS "agentapi")

add_executable(test_AgentApiInput test_AgentApiInput.cpp)
target_include_directories(test_AgentApiInput PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_AgentApiInput PRIVATE sentinel_gui_lib GTest::gtest Qt6::Quick Qt6::Network)
add_test(NAME AgentApiInputTests COMMAND test_AgentApiInput)
sentinel_test_resources(AgentApiInputTests TARGET test_AgentApiInput RESOURCES gpu socket)
set_tests_properties(AgentApiInputTests PROPERTIES LABELS "agentapi" ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_AgentApiDocks test_AgentApiDocks.cpp)
target_include_directories(test_AgentApiDocks PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_AgentApiDocks PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Network)
add_test(NAME AgentApiDocksTests COMMAND test_AgentApiDocks)
sentinel_test_resources(AgentApiDocksTests TARGET test_AgentApiDocks RESOURCES socket)
set_tests_properties(AgentApiDocksTests PROPERTIES LABELS "agentapi" ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_AgentHostMode
    test_AgentHostMode.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/config/AgentHostMode.cpp
)
target_include_directories(test_AgentHostMode PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_AgentHostMode PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME AgentHostModeTests COMMAND test_AgentHostMode)
set_tests_properties(AgentHostModeTests PROPERTIES LABELS "agentapi")

add_executable(test_SymbolSubscriptionManager test_SymbolSubscriptionManager.cpp)
target_include_directories(test_SymbolSubscriptionManager PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_SymbolSubscriptionManager PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME SymbolSubscriptionManagerTests COMMAND test_SymbolSubscriptionManager)
set_tests_properties(SymbolSubscriptionManagerTests PROPERTIES LABELS "agentapi")

add_executable(test_MainWindowSymbolLifecycle test_MainWindowSymbolLifecycle.cpp)
target_include_directories(test_MainWindowSymbolLifecycle PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_MainWindowSymbolLifecycle PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME MainWindowSymbolLifecycleTests COMMAND test_MainWindowSymbolLifecycle)
sentinel_test_resources(MainWindowSymbolLifecycleTests TARGET test_MainWindowSymbolLifecycle RESOURCES gpu socket)
set_tests_properties(MainWindowSymbolLifecycleTests PROPERTIES LABELS "agentapi" ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_SymbolSwitchController
    test_SymbolSwitchController.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/mainwindow/SymbolSwitchController.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/config/AgentHostMode.cpp
)
target_include_directories(test_SymbolSwitchController PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_SymbolSwitchController PRIVATE GTest::gtest Qt6::Core sentinel_core)
add_test(NAME SymbolSwitchControllerTests COMMAND test_SymbolSwitchController)
set_tests_properties(SymbolSwitchControllerTests PROPERTIES LABELS "agentapi")

add_executable(test_AgentApiFacade test_AgentApiFacade.cpp)
target_include_directories(test_AgentApiFacade PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_AgentApiFacade PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets)
add_test(NAME AgentApiFacadeTests COMMAND test_AgentApiFacade)
set_tests_properties(AgentApiFacadeTests PROPERTIES LABELS "agentapi" ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

sentinel_test_paths()
