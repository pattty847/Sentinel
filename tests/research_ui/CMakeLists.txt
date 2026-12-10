add_executable(test_research_ui test_research_ui.cpp)
target_include_directories(test_research_ui PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_research_ui PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test Qt6::Quick)
add_test(NAME ResearchUiTests COMMAND test_research_ui)
set_tests_properties(ResearchUiTests PROPERTIES LABELS "ui;research")

add_executable(test_chart_qml_startup test_chart_qml_startup.cpp)
target_link_libraries(test_chart_qml_startup PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Quick)
# A fresh process per order: an earlier engine must not warm the global QML registry.
foreach(order AppDocks StockDockOnly)
    add_test(NAME ChartQmlStartup${order}Tests COMMAND test_chart_qml_startup
        --gtest_filter=StartupOrder/ChartQmlStartup.TooltipsHaveThemeColoursBeforeTheFirstFrame/${order})
    set_tests_properties(ChartQmlStartup${order}Tests PROPERTIES LABELS "ui;research")
endforeach()
