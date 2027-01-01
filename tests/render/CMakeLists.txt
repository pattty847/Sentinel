include(${CMAKE_SOURCE_DIR}/tests/TestResourceRegistration.cmake)
# Render system tests — TimeAxisMapping

find_package(Qt6 REQUIRED COMPONENTS Core Gui)

add_executable(test_PaperTradingDock test_PaperTradingDock.cpp)
add_dependencies(test_PaperTradingDock sentinel_backtest)
target_include_directories(test_PaperTradingDock PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_PaperTradingDock PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME PaperTradingDockTests COMMAND test_PaperTradingDock)
set_tests_properties(PaperTradingDockTests PROPERTIES LABELS "render;ui")

add_executable(test_FrameStatsWindow test_FrameStatsWindow.cpp)
target_include_directories(test_FrameStatsWindow PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_FrameStatsWindow PRIVATE GTest::gtest_main)
add_test(NAME FrameStatsWindowTests COMMAND test_FrameStatsWindow)
set_tests_properties(FrameStatsWindowTests PROPERTIES LABELS "render")

add_executable(test_TimeAxisMapping test_TimeAxisMapping.cpp)
target_include_directories(test_TimeAxisMapping PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/gui
)
target_link_libraries(test_TimeAxisMapping PRIVATE
    GTest::gtest_main
    Qt6::Core
    Qt6::Gui
)
add_test(NAME TimeAxisMappingTests COMMAND test_TimeAxisMapping)
set_tests_properties(TimeAxisMappingTests PROPERTIES LABELS "render")

# Whole-pixel chart mapping and raster camera behaviour.
add_executable(test_ChartRaster test_ChartRaster.cpp)
target_include_directories(test_ChartRaster PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartRaster PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core Qt6::Gui)
add_test(NAME ChartRasterTests COMMAND test_ChartRaster)
set_tests_properties(ChartRasterTests PROPERTIES LABELS "render")

# GridViewState clamps: wheel, axis drags and direct viewports.
add_executable(test_GridViewState test_GridViewState.cpp)
target_include_directories(test_GridViewState PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_GridViewState PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core Qt6::Gui)
add_test(NAME GridViewStateTests COMMAND test_GridViewState)
set_tests_properties(GridViewStateTests PROPERTIES LABELS "render")

add_executable(test_ChartCamera test_chart_camera.cpp)
target_include_directories(test_ChartCamera PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartCamera PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME ChartCameraTests COMMAND test_ChartCamera)
set_tests_properties(ChartCameraTests PROPERTIES LABELS "render;fast")

add_executable(test_TpoStyle test_TpoStyle.cpp)
target_include_directories(test_TpoStyle PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_TpoStyle PRIVATE GTest::gtest_main sentinel_chart_core)
add_test(NAME TpoStyleTests COMMAND test_TpoStyle)
set_tests_properties(TpoStyleTests PROPERTIES LABELS "render;fast")

add_executable(test_ChartViewController test_chart_view_controller.cpp)
target_include_directories(test_ChartViewController PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartViewController PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME ChartViewControllerTests COMMAND test_ChartViewController)
set_tests_properties(ChartViewControllerTests PROPERTIES LABELS "render;fast")

add_executable(test_CandleInterval test_candle_interval.cpp)
target_include_directories(test_CandleInterval PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_CandleInterval PRIVATE GTest::gtest_main)
add_test(NAME CandleIntervalTests COMMAND test_CandleInterval)
set_tests_properties(CandleIntervalTests PROPERTIES LABELS "render;fast")

add_executable(test_CandleBackfillState test_CandleBackfillState.cpp)
target_include_directories(test_CandleBackfillState PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_CandleBackfillState PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME CandleBackfillStateTests COMMAND test_CandleBackfillState)
set_tests_properties(CandleBackfillStateTests PROPERTIES LABELS "render")

add_executable(test_CandleDataSource test_CandleDataSource.cpp)
target_include_directories(test_CandleDataSource PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_CandleDataSource PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME CandleDataSourceTests COMMAND test_CandleDataSource)
set_tests_properties(CandleDataSourceTests PROPERTIES LABELS "render")

add_executable(test_OrderBookReplicaManager test_OrderBookReplicaManager.cpp)
target_include_directories(test_OrderBookReplicaManager PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_OrderBookReplicaManager PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME OrderBookReplicaManagerTests COMMAND test_OrderBookReplicaManager)
set_tests_properties(OrderBookReplicaManagerTests PROPERTIES LABELS "render")

add_executable(test_CandleStreamController test_CandleStreamController.cpp)
target_include_directories(test_CandleStreamController PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_CandleStreamController PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME CandleStreamControllerTests COMMAND test_CandleStreamController)
set_tests_properties(CandleStreamControllerTests PROPERTIES LABELS "render")

add_executable(test_FlowStreamController test_FlowStreamController.cpp)
target_include_directories(test_FlowStreamController PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_FlowStreamController PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME FlowStreamControllerTests COMMAND test_FlowStreamController)
set_tests_properties(FlowStreamControllerTests PROPERTIES LABELS "render")

add_executable(test_CandleSeriesBuffer test_CandleSeriesBuffer.cpp)
target_include_directories(test_CandleSeriesBuffer PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/gui
)
target_link_libraries(test_CandleSeriesBuffer PRIVATE
    GTest::gtest_main
    sentinel_gui_lib
    Qt6::Core
)
add_test(NAME CandleSeriesBufferTests COMMAND test_CandleSeriesBuffer)
set_tests_properties(CandleSeriesBufferTests PROPERTIES LABELS "render")

# Tick candles: the execution axis with the chart policies on it, and the offline replay's
# reader, session and feed. SENTINEL_EVENT_REPLAY_DAY adds the real-day comparison.
add_executable(test_execution_axis test_execution_axis.cpp)
target_include_directories(test_execution_axis PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_execution_axis PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME ExecutionAxisTests COMMAND test_execution_axis)
add_executable(test_event_replay test_event_replay.cpp)
target_include_directories(test_event_replay PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_event_replay PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core)
add_test(NAME EventReplayTests COMMAND test_event_replay)
set_tests_properties(ExecutionAxisTests EventReplayTests PROPERTIES LABELS "render")

add_executable(test_live_execution_feed test_live_execution_feed.cpp)
target_include_directories(test_live_execution_feed PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_live_execution_feed PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core)
add_test(NAME LiveExecutionFeedTests COMMAND test_live_execution_feed)
set_tests_properties(LiveExecutionFeedTests PROPERTIES LABELS "render" TIMEOUT 180)

add_executable(test_live_volume_feed test_live_volume_feed.cpp)
target_include_directories(test_live_volume_feed PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_live_volume_feed PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core)
add_test(NAME LiveVolumeFeedTests COMMAND test_live_volume_feed)
set_tests_properties(LiveVolumeFeedTests PROPERTIES LABELS "render" TIMEOUT 180)

# The replay in the real window, its scene drawn offscreen (skips without a GPU backend).
find_package(Qt6 REQUIRED COMPONENTS Widgets)
add_executable(test_live_execution_chart test_live_execution_chart.cpp)
target_include_directories(test_live_execution_chart PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_live_execution_chart PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Widgets Qt6::Quick Qt6::Test)
add_test(NAME LiveExecutionChartTests COMMAND test_live_execution_chart)
sentinel_test_resources(LiveExecutionChartTests TARGET test_live_execution_chart RESOURCES gpu)
set_tests_properties(LiveExecutionChartTests PROPERTIES LABELS "render;ui" TIMEOUT 300)

# The live 1 BTC chart in the real window: synthetic source, real feed, adapters and renderer.
add_executable(test_live_volume_chart test_live_volume_chart.cpp)
target_include_directories(test_live_volume_chart PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_live_volume_chart PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Widgets Qt6::Quick Qt6::Test)
add_test(NAME LiveVolumeChartTests COMMAND test_live_volume_chart)
sentinel_test_resources(LiveVolumeChartTests TARGET test_live_volume_chart RESOURCES gpu)
set_tests_properties(LiveVolumeChartTests PROPERTIES LABELS "render;ui" TIMEOUT 300)

add_executable(test_event_replay_chart test_event_replay_chart.cpp)
target_include_directories(test_event_replay_chart PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_event_replay_chart PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Widgets Qt6::Quick)
add_test(NAME EventReplayChartTests COMMAND test_event_replay_chart)
sentinel_test_resources(EventReplayChartTests TARGET test_event_replay_chart RESOURCES gpu)
set_tests_properties(EventReplayChartTests PROPERTIES LABELS "render;ui" TIMEOUT 300)

add_executable(test_AxisLayout test_AxisLayout.cpp)
target_include_directories(test_AxisLayout PRIVATE
    ${CMAKE_SOURCE_DIR}/libs/gui
)
target_link_libraries(test_AxisLayout PRIVATE
    GTest::gtest_main
    sentinel_gui_lib
    Qt6::Core
    Qt6::Gui
)
add_test(NAME AxisLayoutTests COMMAND test_AxisLayout)
set_tests_properties(AxisLayoutTests PROPERTIES LABELS "render")

add_executable(test_PriceAxisModel test_PriceAxisModel.cpp)
target_include_directories(test_PriceAxisModel PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_PriceAxisModel PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME PriceAxisModelTests COMMAND test_PriceAxisModel)

add_executable(test_TimeAxisModel test_TimeAxisModel.cpp)
target_include_directories(test_TimeAxisModel PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_TimeAxisModel PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME TimeAxisModelTests COMMAND test_TimeAxisModel)
set_tests_properties(PriceAxisModelTests TimeAxisModelTests PROPERTIES LABELS "render")

# The calendar is QtCore-only and independent of the GUI singleton and rendering.
add_executable(test_SessionCalendar test_SessionCalendar.cpp ../../libs/gui/models/SessionCalendar.cpp)
target_include_directories(test_SessionCalendar PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_SessionCalendar PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME SessionCalendarTests COMMAND test_SessionCalendar)
set_tests_properties(SessionCalendarTests PROPERTIES LABELS "render")


# Compute recorded in QSGRenderNode::prepare() inside a real
# scene graph (headless via QQuickRenderControl). Skips without a Metal device.
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate Quick)
add_executable(test_qsg_compute_spike test_qsg_compute_spike.cpp)
target_include_directories(test_qsg_compute_spike PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_qsg_compute_spike PRIVATE sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
qt_add_shaders(test_qsg_compute_spike spike_shaders
    GLSL "440"
    PREFIX "/spikeshaders"
    BASE "shaders"
    FILES
        shaders/spike_fill.comp
        shaders/spike_draw.vert
        shaders/spike_draw.frag
)
add_test(NAME QsgComputeSpikeTests COMMAND test_qsg_compute_spike)
sentinel_test_resources(QsgComputeSpikeTests TARGET test_qsg_compute_spike RESOURCES gpu)
set_tests_properties(QsgComputeSpikeTests PROPERTIES LABELS "render")

# GPU price binning parity vs heatmap::binColumn and grid/threshold unit
# tests. GPU cases skip without a compute-capable QRhi;
# SENTINEL_HEATMAP_REAL_PARITY=1 adds the real-recording comparison.
add_executable(test_heatmap_gpu_binner test_heatmap_gpu_binner.cpp)
target_include_directories(test_heatmap_gpu_binner PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_gpu_binner PRIVATE sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
# Test-only kernel candidate that lets fast math fold float-float error terms:
# the runtime precision self-test must reject it.
qt_add_shaders(test_heatmap_gpu_binner test_unguarded_kernel
    GLSL "440"
    HLSL 50
    MSL 12
    PREFIX "/testshaders"
    BASE "${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/shaders"
    DEFINES HEATMAP_UNGUARDED
    FILES "${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/shaders/heatmap_bin.comp"
    OUTPUTS heatmap_bin_unguarded.comp.qsb
)
add_test(NAME HeatmapGpuBinnerTests COMMAND test_heatmap_gpu_binner)
sentinel_test_resources(HeatmapGpuBinnerTests TARGET test_heatmap_gpu_binner RESOURCES gpu)
# HeatmapTileNode on the SpanSet (retention, cap, capacity reports, QRhi
# loss, never-blank transitions) and the bin kernel's fill pass vs the CPU oracle.
add_executable(test_heatmap_tile_node test_heatmap_tile_node.cpp ${CMAKE_SOURCE_DIR}/libs/gui/render/ChartRaster.cpp)
target_include_directories(test_heatmap_tile_node PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_tile_node PRIVATE sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
# Whole-pixel smooth zoom: the reference display shader and the
# reference for the production shader's rest path (byte-identical).
qt_add_shaders(test_heatmap_tile_node slice_a_display_shader
    GLSL "440"
    HLSL 50
    MSL 12
    PREFIX "/slicea"
    BASE "shaders"
    FILES shaders/heatmap_display_slice_a.frag
)
add_test(NAME HeatmapTileNodeTests COMMAND test_heatmap_tile_node)
sentinel_test_resources(HeatmapTileNodeTests TARGET test_heatmap_tile_node RESOURCES gpu)
set_tests_properties(HeatmapTileNodeTests PROPERTIES LABELS "render;heatmap")
# Palette sampling endpoints and CPU/display/intensity shader formula parity.
add_executable(test_heatmap_palette test_heatmap_palette.cpp)
target_include_directories(test_heatmap_palette PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_palette PRIVATE sentinel_heatmap_gpu GTest::gtest_main Qt6::Core)
add_test(NAME HeatmapPaletteTests COMMAND test_heatmap_palette)
set_tests_properties(HeatmapPaletteTests PROPERTIES LABELS "render;heatmap")
# The live edge in the node (draw clip E/L vs the composed oracle, partial
# column, rollover coverage, held/fading retention, no buffer churn, disconnect).
add_executable(test_heatmap_live_node test_heatmap_live_node.cpp)
target_include_directories(test_heatmap_live_node PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_live_node PRIVATE sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
add_test(NAME HeatmapLiveNodeTests COMMAND test_heatmap_live_node)
sentinel_test_resources(HeatmapLiveNodeTests TARGET test_heatmap_live_node RESOURCES gpu)
set_tests_properties(HeatmapLiveNodeTests PROPERTIES LABELS "render;heatmap")
# The lab chart on the production path over a synthetic HMC2 recording.
add_executable(test_lab_item test_lab_item.cpp)
target_include_directories(test_lab_item PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_lab_item PRIVATE sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
add_test(NAME LabItemTests COMMAND test_lab_item)
sentinel_test_resources(LabItemTests TARGET test_lab_item RESOURCES gpu)
set_tests_properties(LabItemTests PROPERTIES LABELS "render;heatmap;lab")
# The main chart (UnifiedGridRenderer) on the GPU heatmap path over a
# synthetic HMC2 recording: settles, column/candle alignment, tf switch coverage,
# QRhi recreation, TPO hosting, clamps, palette parity and
# the Agent API input route on the real DepthChartView.qml.
find_package(Qt6 REQUIRED COMPONENTS QuickPrivate)
add_executable(test_ugr_gpu test_ugr_gpu.cpp)
target_include_directories(test_ugr_gpu PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_ugr_gpu PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::QuickPrivate Qt6::Quick Qt6::Qml)
add_executable(test_chart_view_trace test_chart_view_trace.cpp)
target_include_directories(test_chart_view_trace PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chart_view_trace PRIVATE sentinel_gui_lib sentinel_lab_lib Qt6::Quick)
add_test(NAME ChartViewTraceTests COMMAND test_chart_view_trace)
set_tests_properties(ChartViewTraceTests PROPERTIES LABELS "render" TIMEOUT 300)
# Metal frame-hash golden (golden/frames.json). Exit 77 (skip) only off the owner's Mac.
add_executable(test_chart_golden test_chart_golden.cpp)
target_include_directories(test_chart_golden PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chart_golden PRIVATE sentinel_gui_lib sentinel_lab_lib Qt6::GuiPrivate Qt6::QuickPrivate Qt6::Quick)
add_test(NAME ChartGoldenTests COMMAND test_chart_golden)
sentinel_test_resources(ChartGoldenTests TARGET test_chart_golden RESOURCES gpu)
set_tests_properties(ChartGoldenTests PROPERTIES LABELS "render;heatmap" TIMEOUT 600 SKIP_RETURN_CODE 77)
set_property(TEST ChartGoldenTests APPEND PROPERTY ENVIRONMENT "SENTINEL_GOLDEN_OUT_DIR=${CMAKE_BINARY_DIR}/golden-out")
add_test(NAME CandleOverlayCpuTests COMMAND test_ugr_gpu "--gtest_filter=UgrCandleCpu.*")
# none: UgrCandleCpu.* is the CPU-only subset; the GPU cases run in UgrGpuTests.
sentinel_test_resources(CandleOverlayCpuTests TARGET test_ugr_gpu RESOURCES none)
set_tests_properties(CandleOverlayCpuTests PROPERTIES LABELS "render;fast" TIMEOUT 30)
add_test(NAME UgrTickCpuTests COMMAND test_ugr_gpu "--gtest_filter=UgrTickCpu.*")
# none: UgrTickCpu.* is the CPU-only subset; the GPU cases run in UgrGpuTests.
sentinel_test_resources(UgrTickCpuTests TARGET test_ugr_gpu RESOURCES none)
set_tests_properties(UgrTickCpuTests PROPERTIES LABELS "render;heatmap;fast" TIMEOUT 60)

add_test(NAME UgrGpuTests COMMAND test_ugr_gpu "--gtest_filter=-UgrCandleCpu.*")
sentinel_test_resources(UgrGpuTests TARGET test_ugr_gpu RESOURCES gpu)
set_tests_properties(UgrGpuTests PROPERTIES LABELS "render;heatmap" TIMEOUT 300)
# Guard Malloc regression: the data service dies before the chart.
if(APPLE AND EXISTS /usr/lib/libgmalloc.dylib)
    add_test(NAME UgrGpuServiceTeardownGuardMalloc COMMAND test_ugr_gpu "--gtest_filter=UgrGpu.TheServiceMayDieBeforeTheChart")
    sentinel_test_resources(UgrGpuServiceTeardownGuardMalloc TARGET test_ugr_gpu RESOURCES gpu)
    set_tests_properties(UgrGpuServiceTeardownGuardMalloc PROPERTIES LABELS "render;heatmap" TIMEOUT 300
                         ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
endif()
# The settings dialog, persistence, the toolbar tick selector, the telemetry
# dock and API -> UI sync on the settings model (offscreen widgets, temporary INI
# settings, the synthetic HMC2 recording for the GPU chart cases).
find_package(Qt6 REQUIRED COMPONENTS Test Widgets)
add_executable(test_heatmap_settings_ui test_heatmap_settings_ui.cpp)
target_include_directories(test_heatmap_settings_ui PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_settings_ui PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Test Qt6::Widgets Qt6::Quick)
add_test(NAME HeatmapSettingsUiTests COMMAND test_heatmap_settings_ui)
sentinel_test_resources(HeatmapSettingsUiTests TARGET test_heatmap_settings_ui RESOURCES gpu)
set_tests_properties(HeatmapSettingsUiTests PROPERTIES LABELS "render;heatmap;ui" TIMEOUT 300)
# This subset uses widgets and temporary settings only; no QRhi or socket is needed.
add_test(NAME TimeZoneSettingsTests COMMAND test_heatmap_settings_ui "--gtest_filter=HeatmapSettingsDialogLook.TimeZone*")
# none: the time-zone dialog cases use widgets only, no QRhi window.
sentinel_test_resources(TimeZoneSettingsTests TARGET test_heatmap_settings_ui RESOURCES none)
set_tests_properties(TimeZoneSettingsTests PROPERTIES LABELS "render;ui;fast" TIMEOUT 30)
# Lab outputs never land inside the recording root (links, aliases, missing descendants).
add_executable(test_lab_output_guard test_lab_output_guard.cpp)
target_include_directories(test_lab_output_guard PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_lab_output_guard PRIVATE sentinel_lab_lib GTest::gtest_main Qt6::Core)
add_dependencies(test_lab_output_guard sentinel_lab)
add_test(NAME LabOutputGuardTests COMMAND test_lab_output_guard)
sentinel_test_resources(LabOutputGuardTests TARGET test_lab_output_guard RESOURCES server)
set_tests_properties(LabOutputGuardTests PROPERTIES LABELS "render;lab")
set_property(TEST LabOutputGuardTests APPEND PROPERTY ENVIRONMENT "SENTINEL_LAB_EXECUTABLE=$<TARGET_FILE:sentinel_lab>")
set_tests_properties(HeatmapGpuBinnerTests PROPERTIES LABELS "render;heatmap")
# FM-099: a readback result freed before its frame completes is a silent heap
# write without Guard Malloc; under it a wrong teardown order crashes. Covers the
# binner-first, QRhi-first and scene-graph invalidation orders.
if(APPLE AND EXISTS /usr/lib/libgmalloc.dylib)
    add_test(NAME HeatmapGpuReadbackTeardownGuardMalloc COMMAND test_heatmap_gpu_binner
             "--gtest_filter=HeatmapGpuSelfTest.DestroyingTheBinnerWithTheReadbackInFlightCompletesItFirst:HeatmapGpuLifetime.*")
    sentinel_test_resources(HeatmapGpuReadbackTeardownGuardMalloc TARGET test_heatmap_gpu_binner RESOURCES gpu)
    set_tests_properties(HeatmapGpuReadbackTeardownGuardMalloc PROPERTIES LABELS "render;heatmap"
                         ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
    add_test(NAME HeatmapTileNodeTeardownGuardMalloc COMMAND test_heatmap_tile_node
             "--gtest_filter=HeatmapTileNodeScene.SceneGraphInvalidation*:HeatmapTileNodeScene.QRhiDestroyedFirst*")
    sentinel_test_resources(HeatmapTileNodeTeardownGuardMalloc TARGET test_heatmap_tile_node RESOURCES gpu)
    set_tests_properties(HeatmapTileNodeTeardownGuardMalloc PROPERTIES LABELS "render;heatmap"
                         ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
endif()

add_executable(test_TpoProfileModel test_TpoProfileModel.cpp)
target_include_directories(test_TpoProfileModel PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_TpoProfileModel PRIVATE sentinel_gui_lib GTest::gtest_main)
add_test(NAME TpoProfileModelTests COMMAND test_TpoProfileModel)
set_tests_properties(TpoProfileModelTests PROPERTIES LABELS "render")

# Cell oracle and local-recording benchmark (QCoreApplication, no GPU runs).
add_executable(test_heatmap_cell_query test_heatmap_cell_query.cpp)
target_link_libraries(test_heatmap_cell_query PRIVATE sentinel_heatmap_gpu GTest::gtest_main)
add_test(NAME HeatmapCellQueryTests COMMAND test_heatmap_cell_query)
set_tests_properties(HeatmapCellQueryTests PROPERTIES LABELS "render;heatmap")

add_executable(heatmap_cell_query_bench heatmap_cell_query_bench.cpp)
target_link_libraries(heatmap_cell_query_bench PRIVATE sentinel_heatmap_gpu)

# Footprint numbers per changed frame (no GPU); CTest checks successful output, not timing.
add_executable(footprint_labels_bench footprint_labels_bench.cpp)
set_target_properties(footprint_labels_bench PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(footprint_labels_bench PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(footprint_labels_bench PRIVATE sentinel_gui_lib)
add_test(NAME FootprintLabelsSmokeTests COMMAND footprint_labels_bench)
set_tests_properties(FootprintLabelsSmokeTests PROPERTIES LABELS "render" TIMEOUT 30)

# Closed-bucket policy and the real upload image builder, independent of Qt.
add_executable(test_heatmap_live_continuity
    test_heatmap_live_continuity.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapLive.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapGpuSource.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/heatmap/LiveEdge.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/heatmap/ChunkStore.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/heatmap/TimeComposer.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/heatmap/SparseColumns.cpp
    ${CMAKE_SOURCE_DIR}/libs/core/heatmap/BinCell.cpp
)
set_target_properties(test_heatmap_live_continuity PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_heatmap_live_continuity PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_live_continuity PRIVATE GTest::gtest_main)
add_test(NAME HeatmapLiveContinuityTests COMMAND test_heatmap_live_continuity)
set_tests_properties(HeatmapLiveContinuityTests PROPERTIES LABELS "render;heatmap;fast")

# compile only CPU sources, link QtCore (no GPU required).
add_executable(test_heatmap_source_controller
    test_heatmap_source_controller.cpp
    test_heatmap_live_client.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapLive.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapSourceController.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapSourceController.hpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapCellQuery.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapCellQuery.hpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/NowColumn.cpp
    ${CMAKE_SOURCE_DIR}/libs/gui/render/heatmap/HeatmapGpuSource.cpp
)
target_include_directories(test_heatmap_source_controller PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_heatmap_source_controller PRIVATE sentinel_core GTest::gtest_main Qt6::Core)
add_test(NAME HeatmapSourceControllerTests COMMAND test_heatmap_source_controller)
set_tests_properties(HeatmapSourceControllerTests PROPERTIES LABELS "render;heatmap" TIMEOUT 45)

# Service lifecycle, ordering, settings; CPU only, no recording/live dependency.
add_executable(test_heatmap_plumbing test_heatmap_plumbing.cpp)
target_include_directories(test_heatmap_plumbing PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_heatmap_plumbing PRIVATE sentinel_lab_lib GTest::gtest_main Qt6::Core)
add_test(NAME HeatmapPlumbingTests COMMAND test_heatmap_plumbing)
set_tests_properties(HeatmapPlumbingTests PROPERTIES LABELS "render;heatmap" TIMEOUT 30)

# The production tick chooser over the synthetic recording: allocation rule and the
# DISABLED_ changed-view benchmark. CPU only.
add_executable(test_heatmap_tick_choice test_heatmap_tick_choice.cpp ${CMAKE_SOURCE_DIR}/libs/gui/render/ChartRaster.cpp)
target_include_directories(test_heatmap_tick_choice PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_heatmap_tick_choice PRIVATE sentinel_lab_lib GTest::gtest Qt6::Gui Qt6::Quick)
add_test(NAME HeatmapTickChoiceTests COMMAND test_heatmap_tick_choice)
set_tests_properties(HeatmapTickChoiceTests PROPERTIES LABELS "render;heatmap" TIMEOUT 120)

# The heatmap's now column: the replica book's proven range and its binning (pure CPU).
add_executable(test_now_column test_now_column.cpp)
target_include_directories(test_now_column PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_now_column PRIVATE sentinel_gui_lib GTest::gtest_main)
add_executable(test_now_boundary test_now_boundary.cpp)
target_include_directories(test_now_boundary PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_now_boundary PRIVATE sentinel_gui_lib GTest::gtest)
add_test(NAME NowBoundaryTests COMMAND test_now_boundary)
set_tests_properties(NowBoundaryTests PROPERTIES LABELS "render;heatmap")
add_test(NAME NowColumnTests COMMAND test_now_column)
set_tests_properties(NowColumnTests PROPERTIES LABELS "render;heatmap;fast")

# Liquidity label layout (pure CPU, the bundled MSDF font) and label text.
add_executable(test_heatmap_label_layout test_heatmap_label_layout.cpp)
target_include_directories(test_heatmap_label_layout PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_label_layout PRIVATE sentinel_gui_lib GTest::gtest Qt6::Gui)
add_test(NAME HeatmapLabelLayoutTests COMMAND test_heatmap_label_layout)
set_tests_properties(HeatmapLabelLayoutTests PROPERTIES LABELS "render;heatmap")

# GPU chart labels (gate, cancel/retry, tick/crossfade, symbol
# switch, lifecycle), toolbar modes, range slider, chart menu and Chart tab.
find_package(Qt6 REQUIRED COMPONENTS QuickTest)
add_executable(test_chart_ui test_chart_ui.cpp)
target_include_directories(test_chart_ui PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chart_ui PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Test Qt6::Widgets Qt6::Quick Qt6::QuickTest)
# Tick and Palette icons as if the owner dropped them in: registered by one test at runtime under
# a test-only prefix (the model's iconRoot), never on the production paths.
qt_add_binary_resources(test_chart_ui_icon_drop "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/header-icon-drop/header-icon-drop.qrc"
    DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/header-icon-drop.rcc")
add_dependencies(test_chart_ui test_chart_ui_icon_drop)
target_compile_definitions(test_chart_ui PRIVATE
    SENTINEL_HEADER_ICON_DROP_RCC="${CMAKE_CURRENT_BINARY_DIR}/header-icon-drop.rcc")
add_test(NAME ChartUiTests COMMAND test_chart_ui)
sentinel_test_resources(ChartUiTests TARGET test_chart_ui RESOURCES gpu)
set_tests_properties(ChartUiTests PROPERTIES LABELS "render;heatmap;ui" TIMEOUT 300)

add_executable(test_TradeBubbles test_TradeBubbles.cpp)
target_link_libraries(test_TradeBubbles PRIVATE sentinel_gui_lib GTest::gtest_main)
add_test(NAME TradeBubbleTests COMMAND test_TradeBubbles)
set_tests_properties(TradeBubbleTests PROPERTIES LABELS "render")

# Trade bubbles through the real scene graph and the main chart (GPU; skips without a backend).
add_executable(test_trade_bubble_gpu test_trade_bubble_gpu.cpp)
target_include_directories(test_trade_bubble_gpu PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_trade_bubble_gpu PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::Quick)
add_test(NAME TradeBubbleGpuTests COMMAND test_trade_bubble_gpu)
sentinel_test_resources(TradeBubbleGpuTests TARGET test_trade_bubble_gpu RESOURCES gpu)
set_tests_properties(TradeBubbleGpuTests PROPERTIES LABELS "render" TIMEOUT 120)
add_executable(test_trade_bubble_history test_trade_bubble_history.cpp)
target_link_libraries(test_trade_bubble_history PRIVATE sentinel_gui_lib GTest::gtest_main)
add_test(NAME TradeBubbleHistoryTests COMMAND test_trade_bubble_history)
set_tests_properties(TradeBubbleHistoryTests PROPERTIES LABELS "render")

# W1a: retained DOM buckets, complete ingestion, visibility/follow and freshness.
add_executable(test_dom test_dom.cpp test_tooltip_help.cpp)
target_include_directories(test_dom PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_dom PRIVATE sentinel_gui_lib GTest::gtest Qt6::Test Qt6::Widgets)
add_test(NAME DomTests COMMAND test_dom)
set_tests_properties(DomTests PROPERTIES LABELS "ui;dom" TIMEOUT 60)

# The DOM mutation runner's own timeout test (the runner itself rebuilds the tree: run it by hand).
find_program(SENTINEL_PYTHON3 python3)
if(SENTINEL_PYTHON3)
    # The timeout test imports the runner; list it as an argument for the affected-test graph.
    add_test(NAME DomMutationRunnerTests COMMAND ${SENTINEL_PYTHON3} -I ${CMAKE_CURRENT_SOURCE_DIR}/test_check_dom_mutations.py
        ${CMAKE_CURRENT_SOURCE_DIR}/check_dom_mutations.py)
    set_tests_properties(DomMutationRunnerTests PROPERTIES LABELS "render;fast" TIMEOUT 60)
endif()

add_executable(test_WatchRail test_WatchRail.cpp)
target_include_directories(test_WatchRail PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_WatchRail PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME WatchRailTests COMMAND test_WatchRail)
set_tests_properties(WatchRailTests PROPERTIES LABELS "render;ui" TIMEOUT 60)

add_executable(test_PriceFitter test_price_fitter.cpp)
target_include_directories(test_PriceFitter PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_PriceFitter PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME PriceFitterTests COMMAND test_PriceFitter)
set_tests_properties(PriceFitterTests PROPERTIES LABELS "render;fast")

add_executable(test_LiveEdge test_live_edge.cpp)
target_include_directories(test_LiveEdge PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_LiveEdge PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME LiveEdgeTests COMMAND test_LiveEdge)
set_tests_properties(LiveEdgeTests PROPERTIES LABELS "render;fast")

# The 1 BTC position map and its anchor, pin and notice policy. Pure: no Qt GUI, no feed.
add_executable(test_LiveVolumeMap test_live_volume_map.cpp)
target_include_directories(test_LiveVolumeMap PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_LiveVolumeMap PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME LiveVolumeMapTests COMMAND test_LiveVolumeMap)
set_tests_properties(LiveVolumeMapTests PROPERTIES LABELS "render;fast" TIMEOUT 120)

add_executable(test_LivePlacement test_live_placement.cpp)
target_include_directories(test_LivePlacement PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_LivePlacement PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME LivePlacementTests COMMAND test_LivePlacement)
set_tests_properties(LivePlacementTests PROPERTIES LABELS "render;fast")

add_executable(test_TimeframeCarry test_timeframe_carry.cpp)
target_include_directories(test_TimeframeCarry PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_TimeframeCarry PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME TimeframeCarryTests COMMAND test_TimeframeCarry)
set_tests_properties(TimeframeCarryTests PROPERTIES LABELS "render;fast")

add_executable(test_TimeframeSwitch test_timeframe_switch.cpp)
target_include_directories(test_TimeframeSwitch PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_TimeframeSwitch PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME TimeframeSwitchTests COMMAND test_TimeframeSwitch)
set_tests_properties(TimeframeSwitchTests PROPERTIES LABELS "render;fast")

add_executable(test_ZoomController test_zoom_controller.cpp test_price_camera.cpp)
target_include_directories(test_ZoomController PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ZoomController PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME ZoomControllerTests COMMAND test_ZoomController)
set_tests_properties(ZoomControllerTests PROPERTIES LABELS "render;fast")

add_executable(test_PriceLine test_price_line.cpp)
target_include_directories(test_PriceLine PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_PriceLine PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME PriceLineTests COMMAND test_PriceLine)
set_tests_properties(PriceLineTests PROPERTIES LABELS "render;fast")

add_executable(test_Crosshair test_crosshair.cpp)
target_include_directories(test_Crosshair PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_Crosshair PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME CrosshairTests COMMAND test_Crosshair)
set_tests_properties(CrosshairTests PROPERTIES LABELS "render;fast")

# The vertical guide against the wick vertices the candle overlay wrote (the real chart item, no GPU).
add_executable(test_CrosshairCandle test_crosshair_candle.cpp)
target_include_directories(test_CrosshairCandle PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_CrosshairCandle PRIVATE sentinel_gui_lib GTest::gtest Qt6::Gui Qt6::Quick)
add_test(NAME CrosshairCandleTests COMMAND test_CrosshairCandle)
set_tests_properties(CrosshairCandleTests PROPERTIES LABELS "render;fast" TIMEOUT 120)

add_executable(test_price_axis_label test_price_axis_label.cpp)
target_include_directories(test_price_axis_label PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_price_axis_label PRIVATE GTest::gtest_main)
add_test(NAME PriceAxisLabelTests COMMAND test_price_axis_label)
set_tests_properties(PriceAxisLabelTests PROPERTIES LABELS "render;fast")

add_executable(test_CandleReadout test_candle_readout.cpp ../../libs/gui/datasources/CandleSeriesBuffer.cpp)
target_include_directories(test_CandleReadout PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_CandleReadout PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME CandleReadoutTests COMMAND test_CandleReadout)
set_tests_properties(CandleReadoutTests PROPERTIES LABELS "render;fast")

add_executable(test_MidLock test_mid_lock.cpp)
target_include_directories(test_MidLock PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_MidLock PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME MidLockTests COMMAND test_MidLock)
set_tests_properties(MidLockTests PROPERTIES LABELS "render;fast")

add_executable(test_KeyboardPan test_keyboard_pan.cpp)
target_include_directories(test_KeyboardPan PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_KeyboardPan PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME KeyboardPanTests COMMAND test_KeyboardPan)
set_tests_properties(KeyboardPanTests PROPERTIES LABELS "render;fast")

add_executable(test_WeekdayAxis test_weekday_axis.cpp)
target_include_directories(test_WeekdayAxis PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_WeekdayAxis PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME WeekdayAxisTests COMMAND test_WeekdayAxis)
set_tests_properties(WeekdayAxisTests PROPERTIES LABELS "render;fast")

# Daily stocks on the chart as it is wired: candles, volume, labels, crosshair and the Agent API (no GPU).
add_executable(test_DailyStockAxis test_daily_stock_axis.cpp)
target_include_directories(test_DailyStockAxis PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_DailyStockAxis PRIVATE sentinel_gui_lib GTest::gtest Qt6::Gui Qt6::Quick)
add_test(NAME DailyStockAxisTests COMMAND test_DailyStockAxis)
set_tests_properties(DailyStockAxisTests PROPERTIES LABELS "render;fast" TIMEOUT 120)

add_executable(test_ViewCommands test_view_commands.cpp)
target_include_directories(test_ViewCommands PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ViewCommands PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME ViewCommandsTests COMMAND test_ViewCommands)
set_tests_properties(ViewCommandsTests PROPERTIES LABELS "render;fast")

add_executable(test_FrameProducer test_frame_producer.cpp)
target_include_directories(test_FrameProducer PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_FrameProducer PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME FrameProducerTests COMMAND test_FrameProducer)
set_tests_properties(FrameProducerTests PROPERTIES LABELS "render;fast")

add_executable(test_ChartLayers test_ChartLayers.cpp)
set_target_properties(test_ChartLayers PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_ChartLayers PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartLayers PRIVATE GTest::gtest_main sentinel_gui_lib)
add_test(NAME ChartLayersTests COMMAND test_ChartLayers)
set_tests_properties(ChartLayersTests PROPERTIES LABELS "render")

add_executable(test_StockSessions test_stock_sessions.cpp)
set_target_properties(test_StockSessions PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_StockSessions PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_StockSessions PRIVATE GTest::gtest_main sentinel_gui_lib)
add_test(NAME StockSessionTests COMMAND test_StockSessions)
set_tests_properties(StockSessionTests PROPERTIES LABELS "render")

add_executable(test_ChartLookSettings test_chart_look_settings.cpp)
target_include_directories(test_ChartLookSettings PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartLookSettings PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Test)
add_test(NAME ChartLookSettingsTests COMMAND test_ChartLookSettings)
set_tests_properties(ChartLookSettingsTests PROPERTIES LABELS "render;fast")

add_executable(test_Ladder test_ladder.cpp)
target_include_directories(test_Ladder PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_Ladder PRIVATE GTest::gtest sentinel_gui_lib Qt6::Test Qt6::Quick)
add_test(NAME LadderTests COMMAND test_Ladder)
set_tests_properties(LadderTests PROPERTIES LABELS "render;fast")

# Atlas ownership uses software QSGTextures; no GPU draw is needed for lifetime checks.
add_executable(test_chart_text_texture test_chart_text_texture.cpp)
target_include_directories(test_chart_text_texture PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_chart_text_texture PRIVATE GTest::gtest sentinel_gui_lib Qt6::Quick)
add_test(NAME ChartTextTextureTests COMMAND test_chart_text_texture)
set_tests_properties(ChartTextTextureTests PROPERTIES LABELS "render;fast")
if(APPLE AND EXISTS /usr/lib/libgmalloc.dylib)
    add_test(NAME ChartTextTextureTeardownGuardMalloc COMMAND test_chart_text_texture)
    set_tests_properties(ChartTextTextureTeardownGuardMalloc PROPERTIES LABELS "render"
        ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib" TIMEOUT 300)
endif()

# Wall radar badges and edge pills; the allocation case needs a GPU (skips without).
add_executable(test_LadderBadges test_ladder_badges.cpp)
target_include_directories(test_LadderBadges PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_LadderBadges PRIVATE GTest::gtest sentinel_gui_lib sentinel_lab_lib Qt6::Quick)
add_test(NAME LadderBadgeTests COMMAND test_LadderBadges)
sentinel_test_resources(LadderBadgeTests TARGET test_LadderBadges RESOURCES gpu)
set_tests_properties(LadderBadgeTests PROPERTIES LABELS "render;ui" TIMEOUT 300)
# FM-167: every test main() using lab::OffscreenQuick selects the scene graph first.
add_test(NAME QuickSceneGraphMainGuard
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_quick_scene_graph_main.cmake)
set_tests_properties(QuickSceneGraphMainGuard PROPERTIES LABELS "render;fast;lint")

add_test(NAME QtTestAssertionsInGtestGuard
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_qtest_assertions_in_gtest.cmake)
set_tests_properties(QtTestAssertionsInGtestGuard PROPERTIES LABELS "render;fast;lint")

add_executable(test_LayerVisibility test_layer_visibility.cpp)
target_include_directories(test_LayerVisibility PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_LayerVisibility PRIVATE GTest::gtest_main sentinel_gui_lib)
add_test(NAME LayerVisibilityTests COMMAND test_LayerVisibility)
set_tests_properties(LayerVisibilityTests PROPERTIES LABELS "render;fast")

add_executable(test_ChartRenderSequence test_chart_render_sequence.cpp)
set_target_properties(test_ChartRenderSequence PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_ChartRenderSequence PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ChartRenderSequence PRIVATE GTest::gtest_main)
add_test(NAME ChartRenderSequenceTests COMMAND test_ChartRenderSequence)
set_tests_properties(ChartRenderSequenceTests PROPERTIES LABELS "render;fast")

add_executable(test_RenderPerformance test_render_performance.cpp)
target_include_directories(test_RenderPerformance PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_RenderPerformance PRIVATE sentinel_gui_lib GTest::gtest)
add_test(NAME RenderPerformanceTests COMMAND test_RenderPerformance)
set_tests_properties(RenderPerformanceTests PROPERTIES LABELS "render;fast")

add_executable(test_AnchoredVwap test_AnchoredVwap.cpp)
target_include_directories(test_AnchoredVwap PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_AnchoredVwap PRIVATE sentinel_gui_lib GTest::gtest_main Qt6::Test)
add_test(NAME AnchoredVwapTests COMMAND test_AnchoredVwap)
set_tests_properties(AnchoredVwapTests PROPERTIES LABELS "render" TIMEOUT 60)

add_executable(test_FlowSeriesBuffer test_FlowSeriesBuffer.cpp)
target_include_directories(test_FlowSeriesBuffer PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_FlowSeriesBuffer PRIVATE sentinel_gui_lib GTest::gtest_main Qt6::Core)
add_test(NAME FlowSeriesBufferTests COMMAND test_FlowSeriesBuffer)
set_tests_properties(FlowSeriesBufferTests PROPERTIES LABELS "render" TIMEOUT 30)

add_executable(test_ClientMemoryProbe test_ClientMemoryProbe.cpp)
target_include_directories(test_ClientMemoryProbe PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ClientMemoryProbe PRIVATE sentinel_gui_lib GTest::gtest_main Qt6::Core)
add_test(NAME ClientMemoryProbeTests COMMAND test_ClientMemoryProbe)
set_tests_properties(ClientMemoryProbeTests PROPERTIES LABELS "render;profile" TIMEOUT 150)

add_executable(test_BubblePlacement test_bubble_placement.cpp)
set_target_properties(test_BubblePlacement PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_BubblePlacement PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_BubblePlacement PRIVATE GTest::gtest_main)
add_test(NAME BubblePlacementTests COMMAND test_BubblePlacement)
set_tests_properties(BubblePlacementTests PROPERTIES LABELS "render;fast")

add_executable(test_footprint_lod test_footprint_lod.cpp)
set_target_properties(test_footprint_lod PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_footprint_lod PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_footprint_lod PRIVATE GTest::gtest_main)
add_test(NAME FootprintLodTests COMMAND test_footprint_lod)
set_tests_properties(FootprintLodTests PROPERTIES LABELS "render;fast")

add_executable(test_cvd_series test_cvd_series.cpp ../../libs/gui/models/SessionCalendar.cpp)
set_target_properties(test_cvd_series PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_cvd_series PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_cvd_series PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME CvdSeriesTests COMMAND test_cvd_series)

add_executable(test_chart_text_rule test_chart_text_rule.cpp)
set_target_properties(test_chart_text_rule PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_chart_text_rule PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_chart_text_rule PRIVATE GTest::gtest_main)
add_test(NAME ChartTextRuleTests COMMAND test_chart_text_rule)

add_executable(test_flow_footer_policy test_flow_footer_policy.cpp)
set_target_properties(test_flow_footer_policy PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_flow_footer_policy PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_flow_footer_policy PRIVATE GTest::gtest_main)
add_test(NAME FlowFooterPolicyTests COMMAND test_flow_footer_policy)

add_executable(test_flow_footer_cells test_flow_footer_cells.cpp)
set_target_properties(test_flow_footer_cells PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_flow_footer_cells PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_flow_footer_cells PRIVATE GTest::gtest_main Qt6::Core)
add_test(NAME FlowFooterCellsTests COMMAND test_flow_footer_cells)

add_executable(test_chart_commands test_chart_commands.cpp)
target_include_directories(test_chart_commands PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_chart_commands PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Quick Qt6::Test)
add_test(NAME ChartCommandTests COMMAND test_chart_commands)
set_tests_properties(ChartCommandTests PROPERTIES LABELS "render;ui" TIMEOUT 60)

add_executable(test_shell_chrome test_shell_chrome.cpp)
target_include_directories(test_shell_chrome PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_shell_chrome PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME ShellChromeTests COMMAND test_shell_chrome)
add_executable(test_dock_float_actions test_dock_float_actions.cpp)
target_include_directories(test_dock_float_actions PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_dock_float_actions PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME DockFloatActionsTests COMMAND test_dock_float_actions)
set_tests_properties(DockFloatActionsTests PROPERTIES LABELS "ui" TIMEOUT 60)
set_tests_properties(ShellChromeTests PROPERTIES LABELS "ui" TIMEOUT 60)

add_executable(test_ProfileData test_ProfileDataCache.cpp test_ProfileStreamController.cpp)
target_include_directories(test_ProfileData PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ProfileData PRIVATE GTest::gtest_main sentinel_gui_lib Qt6::Core)
add_test(NAME ProfileDataTests COMMAND test_ProfileData)
set_tests_properties(ProfileDataTests PROPERTIES LABELS "render;profile")

sentinel_test_paths()

# This policy target deliberately has no Qt dependency.
add_executable(test_pane_value_axis test_pane_value_axis.cpp)
set_target_properties(test_pane_value_axis PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_pane_value_axis PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_pane_value_axis PRIVATE GTest::gtest_main)
add_test(NAME PaneValueAxisTests COMMAND test_pane_value_axis)

add_executable(test_rsi_series test_rsi_series.cpp)
set_target_properties(test_rsi_series PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_rsi_series PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_rsi_series PRIVATE GTest::gtest_main)
add_test(NAME RsiSeriesTests COMMAND test_rsi_series)

add_executable(test_rsi_seam test_rsi_seam.cpp)
target_include_directories(test_rsi_seam PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_rsi_seam PRIVATE GTest::gtest_main sentinel_gui_lib)
add_test(NAME RsiSeamTests COMMAND test_rsi_seam)

add_executable(test_pane_layout test_pane_layout.cpp)
set_target_properties(test_pane_layout PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_pane_layout PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_pane_layout PRIVATE GTest::gtest_main)
add_test(NAME PaneLayoutTests COMMAND test_pane_layout)
set_tests_properties(PaneLayoutTests PROPERTIES LABELS "render;fast")

add_executable(test_ProfileRenderer test_ProfileRenderer.cpp)
target_include_directories(test_ProfileRenderer PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ProfileRenderer PRIVATE GTest::gtest sentinel_gui_lib Qt6::GuiPrivate Qt6::Test)
add_test(NAME ProfileRendererTests COMMAND test_ProfileRenderer)
set_tests_properties(ProfileRendererTests PROPERTIES LABELS "render;profile;fast")

add_executable(test_TimeZoomOut test_time_zoomout.cpp test_heatmap_camera_rules.cpp)
target_include_directories(test_TimeZoomOut PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_TimeZoomOut PRIVATE GTest::gtest_main sentinel_chart_core Qt6::Core)
add_test(NAME TimeZoomOutTests COMMAND test_TimeZoomOut)
set_tests_properties(TimeZoomOutTests PROPERTIES LABELS "render;fast")

add_executable(test_ZoomOutLayersCandles test_zoomout_layers_candles.cpp)
target_include_directories(test_ZoomOutLayersCandles PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_ZoomOutLayersCandles PRIVATE GTest::gtest sentinel_gui_lib Qt6::Core Qt6::Gui Qt6::Quick)
add_test(NAME ZoomOutLayersCandlesTests COMMAND test_ZoomOutLayersCandles)
set_tests_properties(ZoomOutLayersCandlesTests PROPERTIES LABELS "render;fast")

# Density policy, chart admission and deterministic queue/cancellation coverage (no GPU).
add_executable(test_heatmap_density test_heatmap_density.cpp)
target_include_directories(test_heatmap_density PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_density PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::Gui Qt6::Quick)
add_test(NAME HeatmapDensityTests COMMAND test_heatmap_density)
set_tests_properties(HeatmapDensityTests PROPERTIES LABELS "render;heatmap;fast" TIMEOUT 120)

add_executable(test_heatmap_density_gpu test_heatmap_density_gpu.cpp)
target_include_directories(test_heatmap_density_gpu PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui ${CMAKE_SOURCE_DIR}/libs/core)
target_link_libraries(test_heatmap_density_gpu PRIVATE sentinel_gui_lib sentinel_lab_lib GTest::gtest Qt6::GuiPrivate Qt6::QuickPrivate Qt6::Quick)
add_test(NAME HeatmapDensityGpuTests COMMAND test_heatmap_density_gpu)
sentinel_test_resources(HeatmapDensityGpuTests TARGET test_heatmap_density_gpu RESOURCES gpu)
set_tests_properties(HeatmapDensityGpuTests PROPERTIES LABELS "render;heatmap" TIMEOUT 300)
if(APPLE AND EXISTS /usr/lib/libgmalloc.dylib)
    add_test(NAME HeatmapDensityTeardownGuardMalloc COMMAND test_heatmap_density_gpu
        "--gtest_filter=HeatmapDensityGpu.SuspendDuringUploadAndCrossfadeThenTeardown")
    sentinel_test_resources(HeatmapDensityTeardownGuardMalloc TARGET test_heatmap_density_gpu RESOURCES gpu)
    set_tests_properties(HeatmapDensityTeardownGuardMalloc PROPERTIES LABELS "render;heatmap" TIMEOUT 300
        ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
endif()

add_executable(test_SketchLab test_SketchLab.cpp)
target_link_libraries(test_SketchLab PRIVATE GTest::gtest sketch_lab_lib Qt6::Test)
add_test(NAME SketchLabTests COMMAND test_SketchLab)
set_tests_properties(SketchLabTests PROPERTIES TIMEOUT 30 LABELS "render;fast" ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_PortfolioDock test_PortfolioDock.cpp)
target_include_directories(test_PortfolioDock PRIVATE ${CMAKE_SOURCE_DIR}/libs/gui)
target_link_libraries(test_PortfolioDock PRIVATE sentinel_gui_lib GTest::gtest Qt6::Widgets Qt6::Test)
add_test(NAME PortfolioDockTests COMMAND test_PortfolioDock)
set_tests_properties(PortfolioDockTests PROPERTIES LABELS "render;ui" ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND Python3_VERSION VERSION_GREATER_EQUAL 3.9)
    add_test(NAME WebullAdapterTests COMMAND ${Python3_EXECUTABLE} -I -B ${CMAKE_CURRENT_SOURCE_DIR}/test_webull_snapshot.py)
    set_tests_properties(WebullAdapterTests PROPERTIES LABELS "render;ui" TIMEOUT 60)
endif()
