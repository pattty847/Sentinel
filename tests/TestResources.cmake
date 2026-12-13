# List every GPU test in _sentinel_gpu_tests and every server test in
# _sentinel_server_tests so CTest assigns the required RESOURCE_LOCK.
# CTest properties shared by test directories, including directories owned by
# other slices. Cross-directory test properties require CMake 3.28.
if(CMAKE_VERSION VERSION_LESS 3.28)
    message(WARNING "CTest resource and cost labels require CMake 3.28 or newer")
    return()
endif()

set(_sentinel_gpu_tests
    QsgComputeSpikeTests HeatmapGpuBinnerTests HeatmapTileNodeTests
    HeatmapLiveNodeTests LabItemTests ChartGoldenTests UgrGpuTests
    UgrGpuServiceTeardownGuardMalloc HeatmapGpuReadbackTeardownGuardMalloc
    HeatmapTileNodeTeardownGuardMalloc HeatmapSettingsUiTests ChartUiTests
    AgentApiInputTests MainWindowSymbolLifecycleTests ResearchUiTests
    TradeBubbleGpuTests HeatmapDensityGpuTests HeatmapDensityTeardownGuardMalloc)
set(_sentinel_server_tests
    CaptureApplicationTests ServerStartupTests LabOutputGuardTests
    RecordingServerStopTests HeatmapChunkWireTests FlowChunkWireTests ShadowRollerTests
    RollerCorruptBlockTests
    ServerFeedAdmissionTests BacktestCoreTests
    ResearchUiTests)
# These suites bind or connect a loopback TCP/TLS or local fanout socket.
# Keep this separate from the server resource lock: offline server-model tests
# need the lock but do not need socket permission.
set(_sentinel_socket_tests
    MetricsRegistryTests CoinbaseRestDeadlineTests SentinelStreamClientWriteTests
    MarketDataEngineConnectTimeoutTests CaptureApplicationTests
    ShadowRollerTests RollerCorruptBlockTests AgentApiInputTests AgentApiDocksTests
    MainWindowSymbolLifecycleTests RecordingServerStopTests HeatmapChunkWireTests
    ServerMetricsTests ServerStartupTests CandleWireTests CandleModelEventLimitTests
    CandleWriteByteLimitTests TradingSnapshotWireTests)
if(UNIX)
    list(APPEND _sentinel_socket_tests CaptureFanoutTests)
endif()
set(_sentinel_integration_tests
    ${_sentinel_server_tests} MarketDataEngineReconnectTests
    MarketDataEngineConnectTimeoutTests SentinelStreamClientWriteTests)
set(_sentinel_lint_tests
    AgentHostModeTests HeatmapPaletteTests HeatmapSettingsUiTests
    ServerFeedAdmissionTests RollerCorruptBlockTests
    CaptureFanoutTests NoLocalStdTypeinfo)
set(_sentinel_processors_two
    RawCaptureTests CaptureVerifierScaleTests CaptureApplicationTests
    CaptureFanoutTests RollerTests ShadowRollerTests RollerCorruptBlockTests
    JournalAnchorTests)
set(_sentinel_fast_tests
    LogThrottleTests LogSinkTests MetricsRegistryTests
    BookAnalyticsTests LiveOrderBookTests MessageDispatcherTests SubscriptionManagerTests
    ProtocolValidationTests SentinelStreamClientParseHelperTests
    RecordingHistoryWireTests CoinbaseRestDeadlineTests
    CaptureRoutingTests TradingCoreTests AlgoTradingTests
    TimeframeAggregatorTests HmcolFormatTests
    RecordingCodecTests BookRecorderTests
    HeatmapTickPolicyTests LiveBookTickTests HeatmapTileTests
    RecordingPageTests PriceLadderTests
    ChunkFetcherTests HeatmapSpanPlannerTests CandleHistoryCacheTests
    FrameStatsWindowTests TimeAxisMappingTests ChartRasterTests
    ChartViewControllerTests ChartCameraTests CandleIntervalTests CandleOverlayCpuTests
    PriceFitterTests LiveEdgeTests LivePlacementTests TimeframeCarryTests TimeframeSwitchTests
    ZoomControllerTests ViewCommandsTests FrameProducerTests ChartLayersTests
    ChartLookSettingsTests LayerVisibilityTests ChartRenderSequenceTests ProfileRendererTests
    GridViewStateTests CandleBackfillStateTests CandleDataSourceTests
    CandleSeriesBufferTests AxisLayoutTests PriceAxisModelTests
    TpoProfileModelTests HeatmapCellQueryTests HeatmapLabelLayoutTests
    AgentApiCodecTests SymbolSubscriptionManagerTests
    ExceptionTypeinfoTests)

set(_sentinel_registered_tests "")
foreach(_sentinel_area IN ITEMS core marketdata capture roller render agentapi
                                trading servermodel market_health fonts research_ui link)
    set(_sentinel_dir "${CMAKE_SOURCE_DIR}/tests/${_sentinel_area}")
    get_property(_sentinel_tests DIRECTORY "${_sentinel_dir}" PROPERTY TESTS)
    foreach(_sentinel_test IN LISTS _sentinel_tests)
        list(APPEND _sentinel_registered_tests "${_sentinel_test}")
        get_property(_sentinel_labels TEST "${_sentinel_test}" DIRECTORY "${_sentinel_dir}" PROPERTY LABELS)
        if(_sentinel_test IN_LIST _sentinel_fast_tests OR "fast" IN_LIST _sentinel_labels)
            list(REMOVE_ITEM _sentinel_labels slow)
            list(APPEND _sentinel_labels fast)
        else()
            list(APPEND _sentinel_labels slow)
        endif()
        set(_sentinel_locks "")
        if(_sentinel_test IN_LIST _sentinel_gpu_tests)
            list(APPEND _sentinel_labels gpu)
            list(APPEND _sentinel_locks gpu)
        endif()
        if(_sentinel_test IN_LIST _sentinel_server_tests)
            list(APPEND _sentinel_locks server)
        endif()
        if(_sentinel_locks)
            set_tests_properties("${_sentinel_test}" DIRECTORY "${_sentinel_dir}"
                PROPERTIES RESOURCE_LOCK "${_sentinel_locks}")
        endif()
        if(_sentinel_test IN_LIST _sentinel_integration_tests)
            list(APPEND _sentinel_labels integration)
        endif()
        if(_sentinel_test IN_LIST _sentinel_lint_tests)
            list(APPEND _sentinel_labels lint)
        endif()
        if(_sentinel_test IN_LIST _sentinel_socket_tests)
            list(APPEND _sentinel_labels socket)
        endif()
        if(_sentinel_test IN_LIST _sentinel_processors_two)
            set_tests_properties("${_sentinel_test}" DIRECTORY "${_sentinel_dir}"
                PROPERTIES PROCESSORS 2)
        endif()
        if(_sentinel_test STREQUAL PriceLadderTests)
            list(APPEND _sentinel_labels servermodel)
        endif()
        list(REMOVE_DUPLICATES _sentinel_labels)
        set_tests_properties("${_sentinel_test}" DIRECTORY "${_sentinel_dir}"
            PROPERTIES LABELS "${_sentinel_labels}")
    endforeach()
endforeach()

foreach(_sentinel_socket_test IN LISTS _sentinel_socket_tests)
    if(NOT _sentinel_socket_test IN_LIST _sentinel_registered_tests)
        message(FATAL_ERROR "Socket test is not registered: ${_sentinel_socket_test}")
    endif()
endforeach()
