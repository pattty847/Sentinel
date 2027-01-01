set(GRID_CORE_SOURCES
    # Main window and controllers
    MainWindowGpu.cpp
    MainWindowGpu.h
    ChartModeController.cpp
    ChartModeController.h
    PerformanceMonitor.cpp
    PerformanceMonitor.hpp
    TradeInputManager.hpp
    TradeInputManager.cpp
    config/AgentHostMode.cpp
    config/AgentHostMode.hpp
    config/TooltipHelp.cpp
    config/TooltipHelp.hpp
    config/GuiConfigStore.cpp
    config/GuiConfigStore.hpp

    # MainWindow modular components
    mainwindow/DockFactory.cpp
    mainwindow/HeatmapChartControls.cpp
    mainwindow/HeatmapChartControls.hpp
    mainwindow/DockFactory.h
    mainwindow/QmlSceneController.cpp
    mainwindow/QmlSceneController.h
    mainwindow/LayoutOrchestrator.cpp
    mainwindow/LayoutOrchestrator.h
    mainwindow/DockVisibilityController.cpp
    mainwindow/DockVisibilityController.hpp
    mainwindow/MenuBuilder.cpp
    mainwindow/MenuBuilder.h
    mainwindow/OfflineReplay.cpp
    mainwindow/OfflineReplay.hpp
    mainwindow/DockFloatActions.cpp
    mainwindow/DockFloatActions.hpp
    mainwindow/ShortcutBinder.cpp
    mainwindow/ShortcutBinder.h
    mainwindow/AgentApiFacade.cpp
    mainwindow/AgentApiFacade.hpp
    mainwindow/AgentApiInput.cpp
    mainwindow/AgentApiInput.hpp
    mainwindow/ChartAgentPort.cpp
    mainwindow/ChartAgentPort.hpp
    mainwindow/AgentApiCodec.cpp
    mainwindow/AgentApiCodec.hpp
    mainwindow/AgentApiOperations.cpp
    mainwindow/AgentApiOperations.hpp
    mainwindow/AgentApiTypes.hpp
    mainwindow/AgentApiSnapshots.cpp
    mainwindow/AgentApiSnapshots.hpp
    mainwindow/LiveTickChart.cpp
    mainwindow/LiveTickChart.hpp
    mainwindow/LiveVolumeChart.cpp
    mainwindow/LiveVolumeChart.hpp
    mainwindow/SymbolSwitchController.cpp
    mainwindow/SymbolSwitchController.hpp
    mainwindow/GuiApiServer.cpp
    mainwindow/GuiApiServer.h

    # Grid system components
    datasources/IGridDataSource.hpp
    datasources/RemoteGridDataSource.hpp
    datasources/OrderBookReplicaManager.hpp
    datasources/OrderBookReplicaManager.cpp
    datasources/CandleStreamController.hpp
    datasources/CandleStreamController.cpp
    datasources/EquityFeed.cpp
    datasources/ExecutionTape.hpp
    datasources/ExecutionTape.cpp
    datasources/EventReplaySession.hpp
    datasources/EventReplaySession.cpp
    datasources/EventReplayFeed.hpp
    datasources/EventReplayFeed.cpp
    datasources/LiveExecutionSession.hpp
    datasources/LiveExecutionSession.cpp
    datasources/LiveExecutionFeed.hpp
    datasources/LiveExecutionFeed.cpp
    datasources/RemoteGridDataSource.cpp
    datasources/FlowStreamController.hpp
    datasources/FlowStreamController.cpp
    datasources/ProfileStreamController.hpp
    datasources/ProfileStreamController.cpp
    datasources/ProfileDataCache.hpp
    datasources/ProfileDataCache.cpp
    datasources/ProfileSnapshot.hpp
    datasources/FlowSeriesBuffer.hpp
    datasources/FlowSeriesBuffer.cpp
    datasources/FlowTimingProbe.hpp
    datasources/FlowTimingProbe.cpp
    datasources/CandleSeriesBuffer.hpp
    datasources/CandleSeriesBuffer.cpp
    UnifiedGridRenderer.cpp
    UnifiedGridRenderer.Init.cpp
    UnifiedGridRenderer.Render.cpp
    UnifiedGridRenderer.Zoom.cpp
    UnifiedGridRenderer.h
    chart/layers/LayerRegistry.cpp
    chart/layers/HeatmapLayer.cpp
    chart/layers/ChartTextLayer.cpp
    chart/feeds/TradeBubbleFeed.cpp
    chart/feeds/VolumeFeed.cpp
    chart/shell/ChartDebugText.cpp
    chart/shell/ChartInputRouter.cpp
    chart/layers/ChartLayerSet.cpp
    chart/layers/VolumeBarLayer.cpp
    chart/layers/StockSessionLayer.cpp
    chart/layers/LadderLayer.cpp
    chart/layers/PriceLineLayer.cpp
    chart/layers/CrosshairLayer.cpp
    chart/layers/LastPriceLabel.cpp
    chart/layers/CrosshairBadge.cpp
    chart/layers/PaneTimeGuide.cpp
    chart/layers/DrawingLayer.cpp
    chart/layers/DrawingReadouts.cpp
    drawing/Geometry.cpp
    drawing/CandleMagnet.cpp
    drawing/ChartDrawing.cpp
    drawing/DrawingHistory.cpp
    drawing/DrawingStudies.cpp
    drawing/DrawingStudyFeed.cpp
    drawing/DrawingEditor.cpp
    drawing/DrawingEditor.hpp
    chart/layers/LadderBadges.cpp
    chart/feeds/FlowBufferAccess.cpp
    chart/feeds/CvdFeed.cpp
    chart/feeds/RsiPaneFeed.cpp
    chart/feeds/StockSessionFeed.cpp
    chart/layers/PaneFurniture.cpp
    chart/layers/CvdLayer.cpp
    chart/layers/RsiLayer.cpp
    chart/layers/FlowFooterLayer.cpp
    chart/feeds/FlowFeed.cpp
    chart/feeds/ProfileFeed.cpp
    chart/layers/ProfileLayer.cpp
    chart/shell/ProfileLookSettings.hpp
    render/profile/ProfileGeometry.cpp
    render/profile/ProfileState.cpp
    render/profile/ProfileNode.cpp
    render/profile/ProfileLevelNode.cpp
    render/profile/ProfileTpoScene.cpp
    chart/layers/FootprintCellsLayer.cpp
    chart/feeds/BookLadderFeed.cpp
    chart/feeds/NowBookFeed.cpp
    chart/feeds/LadderTracker.cpp
    chart/shell/LadderBinding.cpp
    chart/shell/HeatmapChartPort.hpp
    chart/shell/HeatmapChartPort.cpp
    chart/shell/ChartViewQml.hpp
    chart/shell/CandleReadoutQml.hpp
    chart/shell/CandleReadoutQml.cpp
    chart/shell/ChartViewQml.cpp
    chart/shell/ChartDebugQml.hpp
    chart/shell/ChartDebugQml.cpp
    chart/shell/ChartTpoQml.hpp
    chart/shell/ChartTpoQml.cpp
    chart/shell/TpoStyleStore.hpp
    chart/shell/TpoStyleStore.cpp
    chart/shell/TradeBubbleStyleStore.cpp
    chart/shell/TradeBubbleStyleStore.hpp
    widgets/TradeBubbleStyleEditor.cpp
    chart/shell/LayerVisibility.hpp
    chart/shell/PriceAxisMenu.cpp
    chart/shell/ChartLookSettings.hpp
    chart/shell/ChartLookSettings.cpp

    # Axis models for QML integration
    models/DomModel.cpp
    models/DomModel.hpp
    models/DomGrouping.cpp
    models/DomGrouping.hpp
    models/MarketHealth.cpp
    models/MarketHealth.hpp
    models/AxisModel.hpp
    models/AxisModel.cpp
    models/TimeAxisModel.hpp
    models/TimeAxisModel.cpp
    models/PriceAxisModel.hpp
    models/PriceAxisModel.cpp
    models/ChartHeaderRules.hpp
    models/ChartHeaderRules.cpp
    models/LiquidityRangeScale.hpp
    models/LiquidityRangeScale.cpp

    # New modular render architecture (V2)
    render/TpoOverlayRenderer.hpp
    render/TpoOverlayRenderer.cpp
    render/TpoOverlayAnnotations.cpp
    render/TpoOverlayDraw.hpp
    render/TpoProfileModel.hpp
    render/TpoProfileModel.cpp
    render/CandlestickOverlayItem.hpp
    render/CandlestickOverlayItem.cpp
    render/ITimeAxisMappingProvider.hpp
    render/AxisLayout.hpp
    render/AxisLabelFit.hpp
    render/AxisLayout.cpp
    render/AxisTextService.hpp
    render/AxisTextService.cpp
    render/ChartTextPrimitives.hpp
    render/ChartTextAtlas.hpp
    render/ChartTextAtlas.cpp
    render/ChartTextLayout.hpp
    render/ChartTextLayout.cpp
    render/ChartTextDebugNode.hpp
    render/ChartTextDebugNode.cpp
    render/ChartTextNode.hpp
    render/ChartTextNode.cpp
    render/ChartTextRenderer.hpp
    render/ChartTextRenderer.cpp
    render/TimeAxisText.cpp
    render/heatmap/HeatmapLabelLayout.hpp
    render/heatmap/HeatmapLabelLayout.cpp
    render/CandlestickBatched.hpp
    render/CandlestickBatched.cpp
    render/MsdfAtlas.hpp
    render/MsdfAtlas.cpp
    render/MsdfGlyphNode.hpp
    render/MsdfGlyphNode.cpp
    render/AlgoOrderSpans.hpp
    render/AlgoOrderSpans.cpp
    render/AlgoOverlayRenderer.hpp
    render/AlgoOverlayRenderer.cpp
    render/PaperTradeOverlayRenderer.hpp
    render/PaperTradeOverlayRenderer.cpp
    render/PaperTradeOverlayModel.hpp
    render/PaperTradeOverlayModel.cpp
    render/TradeBubbleData.cpp
    render/TradeBubbleNode.cpp
    render/TradeBubbleNode.hpp
    render/TradeBubbleData.hpp
    render/PnlCurveItem.hpp
    render/PnlCurveItem.cpp
)

set(WIDGET_SOURCES
    "widgets/CommentaryFeedDock.cpp"
    "widgets/CopenetFeedDock.cpp"
    "widgets/DockablePanel.cpp"
    "widgets/FontSettingsDialog.cpp"
    "widgets/ChartDock.cpp"
    "widgets/LayoutManager.cpp"
    "widgets/OrderBookDock.cpp"
    "widgets/LeanGaugeWidget.cpp"
    "widgets/SecApiClient.cpp"
    "widgets/SecContact.cpp"
    "widgets/SecFilingDock.cpp"
    "widgets/SecFinancialData.cpp"
    "widgets/SecFinancialOverview.cpp"
    "widgets/SecStatementChart.cpp"
    "widgets/SecStatementsDialog.cpp"
    "widgets/ServiceLocator.cpp"
    "widgets/StatusBar.cpp"
    "widgets/HeatmapSettingsDialog.cpp"
    "widgets/ChartSettingsPreviews.cpp"
    "widgets/ChartSettingsNavigation.cpp"
    "widgets/HeatmapGradientEditor.cpp"
    "widgets/TpoStyleEditor.cpp"
    "widgets/HeatmapTelemetryDock.cpp"
    "widgets/HeaderStripModel.cpp"
    "widgets/QuickTabChain.cpp"
    "widgets/LiquidityRangeSlider.cpp"
    "widgets/WatchlistDock.cpp"
    "widgets/PortfolioDock.cpp"
    "widgets/PortfolioModel.cpp"
    "widgets/WebullReader.cpp"
    "widgets/StockChartDock.cpp"
    "widgets/ResearchProcess.cpp"
    "widgets/ResearchProcess.hpp"
    "widgets/AlgoStopPolicy.hpp"
    "widgets/PaperTradingDock.hpp"
    "widgets/PaperTradingDock.cpp"
)

set(THEME_SOURCES
    "themes/DarkTheme.cpp"
    "themes/HeaderMenuStyle.cpp"
    "themes/WidgetToolTips.cpp"
    "themes/FontManager.cpp"
    "themes/ThemeBridge.cpp"
    "themes/ThemeManager.cpp"
)

set(GUI_SOURCES ${GRID_CORE_SOURCES} ${WIDGET_SOURCES} ${THEME_SOURCES})

add_library(sentinel_chart_core STATIC
    render/ChartRaster.hpp
    render/ChartRaster.cpp
    render/GridViewState.hpp
    render/GridViewState.cpp
    render/TimeAxisMapping.hpp
    render/FrameContext.hpp
    render/FrameContextBuilder.hpp
    render/FrameContextBuilder.cpp
    chart/core/ChartFrame.hpp
    chart/core/FrameProducer.hpp
    chart/core/FrameProducer.cpp
    chart/core/FrameAck.hpp
    chart/core/PaneCamera.hpp
    chart/core/PaneValueAxis.hpp
    chart/core/RsiSeries.hpp
    chart/core/StockSessionBands.hpp
    chart/core/ChartCamera.hpp
    chart/core/ChartCamera.cpp
    chart/core/ChartSession.hpp
    chart/core/WeekdayAxis.hpp
    chart/core/WeekdayAxis.cpp
    chart/core/TimeAxisPolicy.hpp
    chart/core/TimeAxisPolicy.cpp
    models/ChartInterval.hpp
    chart/core/LiveTickPolicy.hpp
    chart/core/LiveTickPolicy.cpp
    chart/core/LiveVolumeMap.hpp
    chart/core/LiveVolumeMap.cpp
    chart/core/LiveVolumePolicy.hpp
    chart/core/LiveVolumePolicy.cpp
    chart/core/ExecutionAxis.hpp
    chart/core/ExecutionAxis.cpp
    chart/core/PriceFitter.hpp
    chart/core/PriceCameraLimits.hpp
    chart/core/PriceFitter.cpp
    chart/core/TimeframeSwitch.hpp
    chart/core/TimeframeSwitch.cpp
    chart/core/PriceCarryPolicy.hpp
    chart/core/PriceCarryPolicy.cpp
    chart/core/LiveEdge.hpp
    chart/core/LiveEdge.cpp
    chart/core/LivePlacement.hpp
    chart/core/LivePlacement.cpp
    chart/core/LiveVolumePlacement.cpp
    chart/core/MidLock.hpp
    chart/core/MidLock.cpp
    chart/core/KeyboardPan.hpp
    chart/core/KeyboardPan.cpp
    chart/core/PriceLine.hpp
    chart/core/PriceLine.cpp
    chart/core/Crosshair.hpp
    chart/core/Crosshair.cpp
    chart/core/CandleLabelPolicy.hpp
    chart/core/CandleReadout.hpp
    chart/core/CandleReadout.cpp
    chart/core/CandleHover.hpp
    chart/core/CandleHover.cpp
    chart/core/BarCountdown.hpp
    chart/core/BarCountdown.cpp
    chart/core/ZoomController.hpp
    chart/core/ZoomController.cpp
    chart/core/WheelInterpreter.hpp
    chart/core/ZoomGlide.hpp
    chart/core/ZoomGlide.cpp
    chart/core/ZoomGlideState.hpp
    chart/core/ChartPorts.hpp
    chart/core/PublishedFrame.hpp
    chart/core/PublishedFrame.cpp
    chart/core/ChartViewController.hpp
    chart/core/ChartViewController.cpp
    chart/core/ViewCommands.hpp
    chart/core/ViewCommands.cpp
    chart/core/TpoStyle.hpp
    chart/core/TpoStyle.cpp
)
target_include_directories(sentinel_chart_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sentinel_chart_core PUBLIC sentinel_core Qt6::Core)

# Create the main library target
add_library(sentinel_gui_lib ${GUI_SOURCES})

# GPU heatmap price binning (integration slice S4). Its own target so the lab,
# tests and (from S6) sentinel_gui_lib link the same code without the whole GUI.
add_library(sentinel_heatmap_gpu STATIC
    models/PriceUnits.hpp # display units: the heatmap tooltip and every widget share it
    models/PriceUnits.cpp
    models/DisplayTime.hpp # the chart's display time zone: every chart time label shares it
    models/DisplayTime.cpp
    models/SessionCalendar.hpp
    models/SessionCalendar.cpp
    render/heatmap/HeatmapBinGrid.hpp
    render/heatmap/HeatmapGpuSource.hpp
    render/heatmap/HeatmapGpuSource.cpp
    render/heatmap/HeatmapPalette.hpp
    render/heatmap/HeatmapPalette.cpp
    render/heatmap/HeatmapGpuLayer.hpp
    render/heatmap/HeatmapGpuLayer.cpp
    render/heatmap/HeatmapSettingsStore.hpp
    render/heatmap/HeatmapSettingsStore.cpp
    render/heatmap/HeatmapSettingsModel.hpp
    render/heatmap/HeatmapSettingsModel.cpp
    render/heatmap/HeatmapDataService.hpp
    render/heatmap/HeatmapDataService.cpp
    render/heatmap/HeatmapLive.hpp
    render/heatmap/HeatmapLive.cpp
    render/heatmap/HeatmapSourceController.hpp
    render/heatmap/HeatmapSourceController.cpp
    render/heatmap/HeatmapWalls.hpp
    render/heatmap/HeatmapCellQuery.hpp
    render/heatmap/HeatmapCellQuery.cpp
    render/heatmap/HeatmapLabelMatch.hpp
    render/heatmap/HeatmapLabelMatch.cpp
    render/heatmap/HeatmapGpuSelfTest.hpp
    render/heatmap/HeatmapGpuSelfTest.cpp
    render/heatmap/HeatmapGpuBinner.hpp
    render/heatmap/HeatmapGpuBinner.cpp
    render/heatmap/MarketTime.hpp
    render/heatmap/NowColumn.hpp
    render/heatmap/NowColumn.cpp
    render/heatmap/HeatmapTileNode.hpp
    render/heatmap/HeatmapTileNode.cpp
)
qt_add_shaders(sentinel_heatmap_gpu heatmap_gpu_shaders
    GLSL "440"
    HLSL 50
    MSL 12
    PREFIX "/heatmapgpu"
    BASE "render/heatmap/shaders"
    FILES
        render/heatmap/shaders/heatmap_bin.comp
        render/heatmap/shaders/heatmap_display.vert
        render/heatmap/shaders/heatmap_display.frag
)
# The same kernel with GLSL `precise` float-float: used when the fast kernel
# fails the runtime precision self-test (HeatmapGpuSelfTest).
qt_add_shaders(sentinel_heatmap_gpu heatmap_gpu_precise_shader
    GLSL "440"
    HLSL 50
    MSL 12
    PREFIX "/heatmapgpu"
    BASE "render/heatmap/shaders"
    DEFINES HEATMAP_PRECISE
    FILES render/heatmap/shaders/heatmap_bin.comp
    OUTPUTS heatmap_bin_precise.comp.qsb
)
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
target_include_directories(sentinel_heatmap_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sentinel_heatmap_gpu
    PUBLIC sentinel_core Qt6::Core Qt6::Gui Qt6::Quick
    PRIVATE Qt6::GuiPrivate
)

# Lab: benchmark/inspection harness around the production heatmap GPU path.
add_library(sentinel_lab_lib
    lab/LabSources.hpp
    lab/LabSources.cpp
    lab/LabData.hpp
    lab/LabData.cpp
    lab/LabItem.hpp
    lab/LabItem.cpp
    lab/Bench.hpp
    lab/Bench.cpp
    lab/S5Bench.hpp
    lab/S5Bench.cpp
    lab/OffscreenQuick.hpp
    lab/OffscreenQuick.cpp
    lab/RhiBackend.hpp
    lab/RhiBackend.cpp
)
set_target_properties(sentinel_lab_lib PROPERTIES AUTOMOC ON)

set_source_files_properties(qml/header/HeaderTokens.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# List every Sentinel.Charts QML_ELEMENT type in this module's SOURCES;
# compiling it into sentinel_gui_lib alone does not register the type.
# Create the QML module
qt6_add_qml_module(sentinel_gui_lib
    URI Sentinel.Charts
    VERSION 1.0
    NO_PLUGIN
    SOURCES
        render/ChartTheme.hpp
        render/ChartPaneItem.hpp
        render/ChartPaneItem.cpp
        chart/shell/PaneLayoutQml.hpp
        chart/shell/PaneMenu.cpp
        render/TradeBubbleOverlayItem.hpp
        render/TradeBubbleOverlayItem.cpp
        render/CandlestickOverlayItem.hpp
        render/CandlestickOverlayItem.cpp
        render/AlgoOrderSpans.hpp
        render/AlgoOrderSpans.cpp
        render/AlgoOverlayRenderer.hpp
        render/AlgoOverlayRenderer.cpp
        render/PaperTradeOverlayRenderer.hpp
        render/PaperTradeOverlayRenderer.cpp
        render/PaperTradeOverlayModel.hpp
        render/PaperTradeOverlayModel.cpp
        render/HeaderSvgIcon.hpp
        render/HeaderSvgIcon.cpp
    QML_FILES
        qml/CandleReadout.qml
        qml/FeedMarks.qml
        qml/LayerReadout.qml
        qml/ChartToolTip.qml
        qml/DepthChartView.qml
        qml/PaneActions.qml
        qml/DrawingPicker.qml
        qml/StockChartView.qml
        qml/header/ChartHeader.qml
        qml/header/DrawingMenuButton.qml
        qml/header/IntervalEntry.qml
        qml/header/HButton.qml
        qml/header/HDivider.qml
        qml/header/HIcon.qml
        qml/header/HeaderStrip.qml
        qml/header/HeaderTokens.qml
        qml/header/MagnetButton.qml
    RESOURCES
        # The header files import their directory ("."), whose qmldir names the token singleton.
        qml/header/qmldir
)

set(SENTINEL_SVG_DIR "${CMAKE_SOURCE_DIR}/resources/svg")
set(SENTINEL_SVG_FILES
    "${SENTINEL_SVG_DIR}/chevron_down.svg"
    "${SENTINEL_SVG_DIR}/chevron_up.svg"
    "${SENTINEL_SVG_DIR}/checkbox_tick.svg"
    "${SENTINEL_SVG_DIR}/menu_check.svg"
    "${SENTINEL_SVG_DIR}/menu_chevron.svg"
    "${SENTINEL_SVG_DIR}/menu_chevron_off.svg"
    "${SENTINEL_SVG_DIR}/menu_chevron_on.svg"
    "${SENTINEL_SVG_DIR}/menu_radio.svg"
    "${SENTINEL_SVG_DIR}/full_screen.svg"
    "${SENTINEL_SVG_DIR}/refresh.svg"
)

set(SENTINEL_FONT_DIR "${CMAKE_SOURCE_DIR}/resources/fonts/RobotoMono")
set(SENTINEL_FONT_FILES
    "${SENTINEL_FONT_DIR}/RobotoMono-Regular.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-Medium.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-Bold.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-Light.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-SemiBold.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-ExtraLight.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-Thin.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-Italic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-BoldItalic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-LightItalic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-MediumItalic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-SemiBoldItalic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-ExtraLightItalic.ttf"
    "${SENTINEL_FONT_DIR}/RobotoMono-ThinItalic.ttf"
)

set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Regular.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Regular.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Medium.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Medium.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Bold.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Bold.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Light.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Light.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-SemiBold.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-SemiBold.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-ExtraLight.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-ExtraLight.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Thin.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Thin.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-Italic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-Italic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-BoldItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-BoldItalic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-LightItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-LightItalic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-MediumItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-MediumItalic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-SemiBoldItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-SemiBoldItalic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-ExtraLightItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-ExtraLightItalic.ttf")
set_source_files_properties("${SENTINEL_FONT_DIR}/RobotoMono-ThinItalic.ttf" PROPERTIES QT_RESOURCE_ALIAS "fonts/RobotoMono/RobotoMono-ThinItalic.ttf")

set_source_files_properties("${SENTINEL_SVG_DIR}/menu_chevron.svg" PROPERTIES QT_RESOURCE_ALIAS "menu_chevron.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/menu_chevron_off.svg" PROPERTIES QT_RESOURCE_ALIAS "menu_chevron_off.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/menu_chevron_on.svg" PROPERTIES QT_RESOURCE_ALIAS "menu_chevron_on.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/menu_radio.svg" PROPERTIES QT_RESOURCE_ALIAS "menu_radio.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/menu_check.svg" PROPERTIES QT_RESOURCE_ALIAS "menu_check.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/chevron_down.svg" PROPERTIES QT_RESOURCE_ALIAS "chevron_down.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/chevron_up.svg" PROPERTIES QT_RESOURCE_ALIAS "chevron_up.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/checkbox_tick.svg" PROPERTIES QT_RESOURCE_ALIAS "checkbox_tick.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/full_screen.svg" PROPERTIES QT_RESOURCE_ALIAS "full_screen.svg")
set_source_files_properties("${SENTINEL_SVG_DIR}/refresh.svg" PROPERTIES QT_RESOURCE_ALIAS "refresh.svg")

qt_add_resources(sentinel_gui_lib sentinel_svg_resources
    PREFIX "/svg"
    FILES
        ${SENTINEL_SVG_FILES}
)

# The header's icons (the owner's set, 24 x 24 viewBox, in colour): :/header-icons/color/<name>.svg.
# An explicit list (no CONFIGURE_DEPENDS glob: it leaves the build graph dirty for every
# affected-tests selection). The optional icons are menu entries the owner has yet to draw
# (TOKENS.md, Layer menus): each is taken when its file exists, and the folder is a configure
# dependency, so dropping the file in is the whole change (the next build reconfigures).
set(SENTINEL_HEADER_ICON_NAMES
    arrow candles candles-hollow candles-line crosshair cvd delta extend footprint heatmap mp naked-levels orderbook
    sessions squares wall-radar watchlist)
set(SENTINEL_HEADER_OPTIONAL_ICON_NAMES tick palette)
set(SENTINEL_HEADER_ICON_DIR "${CMAKE_SOURCE_DIR}/resources/icons/header/color")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SENTINEL_HEADER_ICON_DIR}")
foreach(icon IN LISTS SENTINEL_HEADER_OPTIONAL_ICON_NAMES)
    if(EXISTS "${SENTINEL_HEADER_ICON_DIR}/${icon}.svg")
        list(APPEND SENTINEL_HEADER_ICON_NAMES ${icon})
    endif()
endforeach()
set(SENTINEL_HEADER_ICON_FILES)
foreach(icon IN LISTS SENTINEL_HEADER_ICON_NAMES)
    list(APPEND SENTINEL_HEADER_ICON_FILES "${SENTINEL_HEADER_ICON_DIR}/${icon}.svg")
endforeach()
qt_add_resources(sentinel_gui_lib sentinel_header_icons
    PREFIX "/header-icons"
    BASE "${CMAKE_SOURCE_DIR}/resources/icons/header"
    FILES
        ${SENTINEL_HEADER_ICON_FILES}
)

# App icon: main.cpp sets it as the window and Dock icon (the GUI is not a macOS bundle).
qt_add_resources(sentinel_gui_lib sentinel_brand_resources
    PREFIX "/brand"
    BASE "${CMAKE_SOURCE_DIR}/resources/brand"
    FILES
        "${CMAKE_SOURCE_DIR}/resources/brand/sentinel-app-icon.png"
)

qt_add_resources(sentinel_gui_lib sentinel_ui_fonts
    PREFIX "/"
    FILES
        ${SENTINEL_FONT_FILES}
)

qt_add_shaders(sentinel_gui_lib heatmap_shaders
    BATCHABLE
    GLSL
        "330,440"
    PREFIX
        "/shaders"
    BASE
        "render/shaders"
    FILES
        render/shaders/heatmap_msdf.vert
        render/shaders/heatmap_msdf.frag
        render/shaders/trade_bubble.vert
        render/shaders/trade_bubble.frag
)

target_include_directories(sentinel_gui_lib
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/render
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/chart/shell
)

# Dependencies found in root CMakeLists.txt via vcpkg

target_link_libraries(sentinel_gui_lib
    PUBLIC
        sentinel_profile
        sentinel_chart_core
        sentinel_heatmap_gpu
        sentinel_core
        msdfgen::msdfgen
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
        Qt6::Quick
        Qt6::Qml
        Qt6::QuickControls2
        Qt6::Svg
)

# QRhi (semi-public) for incremental heatmap texture uploads on Metal/D3D/Vulkan.
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
target_link_libraries(sentinel_gui_lib PRIVATE Qt6::GuiPrivate)
target_include_directories(sentinel_lab_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sentinel_lab_lib
    PUBLIC sentinel_core sentinel_heatmap_gpu Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml Qt6::QuickControls2
    PRIVATE Qt6::GuiPrivate
)
if(WIN32)
    target_link_libraries(sentinel_lab_lib PRIVATE d3d12) # D3D12GetDebugInterface (SENTINEL_RHI_DEBUG=2)
endif()

# The GUI reads QML and research scripts from the source tree it was built from, so
# these three units carry the checkout path. Keep it off the rest of the library:
# a -D path differs per checkout and makes every unit with it miss ccache.
set_source_files_properties(
    mainwindow/QmlSceneController.cpp
    widgets/StockChartDock.cpp
    widgets/ResearchProcess.cpp
    PROPERTIES COMPILE_DEFINITIONS SENTINEL_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

qt_add_resources(sentinel_gui_lib portfolio_adapter PREFIX "/" FILES widgets/webull_snapshot.py)

qt_add_resources(sentinel_gui_lib "resources"
    PREFIX
        "/resources"
    FILES
        # Add resource files here if any, e.g., icons
)

# Automatically run MOC, UIC, and RCC
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# =============================================================================
# MIGRATION SAFETY: ENHANCED COMPILER WARNINGS
# =============================================================================
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(sentinel_gui_lib PRIVATE
        -Wall -Wextra
        -Wno-unused-parameter
        -Wno-sign-conversion   # Qt/Boost has many sign conversions
        -Wno-shadow           # Qt macros cause shadow warnings
    )
    target_compile_options(sentinel_lab_lib PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_compile_options(sentinel_heatmap_gpu PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

qt_add_shaders(sentinel_gui_lib profile_shaders
    GLSL "440"
    HLSL 50
    MSL 12
    PREFIX "/profile"
    BASE "render/profile"
    FILES render/profile/profile.vert render/profile/profile.frag
)
