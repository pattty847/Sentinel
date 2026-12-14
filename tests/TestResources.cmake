# Turns each test's sentinel_test_resources() declaration (TestResourceRegistration.cmake)
# into RESOURCE_LOCK and labels, and fails configure when a test needs a lock it does
# not declare. The other lists below are still hand-kept.
# CTest properties shared by test directories, including directories owned by
# other slices. Cross-directory test properties require CMake 3.28.
if(CMAKE_VERSION VERSION_LESS 3.28)
    message(WARNING "CTest resource and cost labels require CMake 3.28 or newer")
    return()
endif()

# Tests that hold the server lock are integration tests too.
set(_sentinel_integration_tests
    MarketDataEngineReconnectTests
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

# Needs a test shows in its own source files. A test needs a lock when every pattern of
# the list matches the text of the sources of its executable. The scan reads only those
# files, not the headers they include, so a need that lives only in a shared header or
# in a library the test links is not seen: AgentApiInputTests,
# MainWindowSymbolLifecycleTests and ResearchUiTests rely on their declaration alone,
# and so does ServerMetricsTests, which starts its server through a fixture header.
#   gpu     the test builds a real QQuickWindow through lab::OffscreenQuick
#   server  the test starts a SentinelStreamServer listener (server->start(), fixture.start())
set(_sentinel_need_gpu "OffscreenQuick")
set(_sentinel_need_server "SentinelStreamServer" "(server|fixture)[A-Za-z_]*(->|\\.)start\\(\\)")

# Text of the source files of an executable target.
function(_sentinel_target_text target out)
    set(_text "")
    if(TARGET "${target}")
        get_target_property(_srcdir "${target}" SOURCE_DIR)
        get_target_property(_sources "${target}" SOURCES)
        foreach(_source IN LISTS _sources)
            if(NOT _source MATCHES "\\$<" AND _source MATCHES "\\.(cpp|cc)$")
                cmake_path(ABSOLUTE_PATH _source BASE_DIRECTORY "${_srcdir}" NORMALIZE OUTPUT_VARIABLE _abs)
                if(EXISTS "${_abs}")
                    file(READ "${_abs}" _body)
                    string(APPEND _text "${_body}\n")
                endif()
            endif()
        endforeach()
    endif()
    set(${out} "${_text}" PARENT_SCOPE)
endfunction()

foreach(_sentinel_area IN ITEMS core marketdata capture roller render agentapi
                                trading servermodel market_health fonts research_ui link)
    set(_sentinel_dir "${CMAKE_SOURCE_DIR}/tests/${_sentinel_area}")
    get_property(_sentinel_tests DIRECTORY "${_sentinel_dir}" PROPERTY TESTS)
    foreach(_sentinel_test IN LISTS _sentinel_tests)
        get_property(_sentinel_labels TEST "${_sentinel_test}" DIRECTORY "${_sentinel_dir}" PROPERTY LABELS)
        if(_sentinel_test IN_LIST _sentinel_fast_tests OR "fast" IN_LIST _sentinel_labels)
            list(REMOVE_ITEM _sentinel_labels slow)
            list(APPEND _sentinel_labels fast)
        else()
            list(APPEND _sentinel_labels slow)
        endif()
        get_property(_sentinel_resources TEST "${_sentinel_test}" DIRECTORY "${_sentinel_dir}"
            PROPERTY SENTINEL_RESOURCES)
        get_property(_sentinel_command TEST "${_sentinel_test}" DIRECTORY "${_sentinel_dir}" PROPERTY SENTINEL_COMMAND)
        set(_sentinel_text "")
        if(_sentinel_command)
            list(GET _sentinel_command 0 _sentinel_exe)
            _sentinel_target_text("${_sentinel_exe}" _sentinel_text)
        endif()
        foreach(_sentinel_need IN ITEMS gpu server)
            set(_sentinel_shown TRUE)
            foreach(_sentinel_pattern IN LISTS _sentinel_need_${_sentinel_need})
                if(NOT _sentinel_text MATCHES "${_sentinel_pattern}")
                    set(_sentinel_shown FALSE)
                endif()
            endforeach()
            if(_sentinel_shown AND NOT _sentinel_need IN_LIST _sentinel_resources
               AND NOT "none" IN_LIST _sentinel_resources)
                message(SEND_ERROR "Test ${_sentinel_test} needs the ${_sentinel_need} lock but does not declare it: "
                    "add sentinel_test_resources(${_sentinel_test} RESOURCES ${_sentinel_need}) after its add_test()")
            endif()
        endforeach()
        set(_sentinel_locks "")
        if("gpu" IN_LIST _sentinel_resources)
            list(APPEND _sentinel_labels gpu)
            list(APPEND _sentinel_locks gpu)
        endif()
        if("server" IN_LIST _sentinel_resources)
            list(APPEND _sentinel_locks server)
        endif()
        if(_sentinel_locks)
            set_tests_properties("${_sentinel_test}" DIRECTORY "${_sentinel_dir}"
                PROPERTIES RESOURCE_LOCK "${_sentinel_locks}")
        endif()
        if("server" IN_LIST _sentinel_resources OR _sentinel_test IN_LIST _sentinel_integration_tests)
            list(APPEND _sentinel_labels integration)
        endif()
        if(_sentinel_test IN_LIST _sentinel_lint_tests)
            list(APPEND _sentinel_labels lint)
        endif()
        if("socket" IN_LIST _sentinel_resources)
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
