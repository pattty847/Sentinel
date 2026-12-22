cmake_minimum_required(VERSION 3.22)

# Reduce CMake message verbosity (only show STATUS and above, suppress NOTICE)
if(NOT DEFINED CMAKE_MESSAGE_LOG_LEVEL)
    set(CMAKE_MESSAGE_LOG_LEVEL STATUS CACHE STRING "CMake log level" FORCE)
endif()

# ────────────────────────────────────────────────────────────────
# PROJECT
# ────────────────────────────────────────────────────────────────
project(sentinel LANGUAGES CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_GENERATOR MATCHES "^Ninja")
    # Bound Qt autogen processes separately from Ninja's compile worker limit.
    set(CMAKE_AUTOGEN_PARALLEL 2)
    set(SENTINEL_STREAM_COMPILE_POOL sentinel_stream_compile)
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS "${SENTINEL_STREAM_COMPILE_POOL}=2")
endif()

# Compiler cache: shared by every checkout and agent worktree. base_dir makes
# paths inside this checkout relative so identical sources hit across trees.
option(SENTINEL_USE_CCACHE "Use ccache when it is installed" ON)
option(SENTINEL_CCACHE_FILE_CLONE "Use macOS ccache file clones for fewer writes at the cost of larger cache entries" OFF)
find_program(SENTINEL_CCACHE_PROGRAM ccache)
if(SENTINEL_USE_CCACHE AND SENTINEL_CCACHE_PROGRAM AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER
        "${SENTINEL_CCACHE_PROGRAM}" "base_dir=${CMAKE_SOURCE_DIR}" "hash_dir=false")
    if(SENTINEL_CCACHE_FILE_CLONE AND CMAKE_SYSTEM_NAME STREQUAL "Darwin"
       AND CMAKE_GENERATOR STREQUAL "Ninja" AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
        execute_process(COMMAND "${SENTINEL_CCACHE_PROGRAM}" --get-config file_clone
                        RESULT_VARIABLE clone_probe OUTPUT_QUIET ERROR_QUIET)
        if(clone_probe EQUAL 0)
            list(PREPEND CMAKE_CXX_COMPILER_LAUNCHER /bin/bash "${CMAKE_SOURCE_DIR}/scripts/dev/ccache-clone.sh")
        else()
            message(WARNING "ccache file_clone unavailable, keeping default cache settings")
        endif()
    endif()
    message(STATUS "ccache: ${SENTINEL_CCACHE_PROGRAM}")
endif()

# Platform detection
if(WIN32)
    set(SENTINEL_PLATFORM "Windows")
    add_definitions(-D_WIN32_WINNT=0x0A00)
elseif(APPLE)
    set(SENTINEL_PLATFORM "macOS")
elseif(UNIX)
    set(SENTINEL_PLATFORM "Linux")
endif()

option(SENTINEL_USE_GPU "Enable experimental GPU compute paths" OFF)

# ────────────────────────────────────────────────────────────────
# MSVC FIXES (Do not remove)
# ────────────────────────────────────────────────────────────────
if (MSVC)
    # (/EHsc) ensures proper C++ exception handling semantics in MSVC, silencing noisy warnings about unhandled exception models.
    # (/bigobj) enables larger object files, improving build performance and reducing the number of files in the build directory.
    # Changes obj file size from 65,279 addressable sections to 4,294,967,295 addressable sections, useful for boost::beast.
    add_compile_options(/EHsc /bigobj)

    # Release flags
    # (/O2 /GL /DNDEBUG) sets MSVC release optimizations: /O2 enables maximum optimization, /GL enables whole-program optimization,
    # and /DNDEBUG disables debug code to produce efficient release binaries.
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O2 /GL /DNDEBUG")
endif()

# ────────────────────────────────────────────────────────────────
# DEPENDENCIES
# All C++ libraries are resolved via vcpkg toolchain on all platforms.
# ────────────────────────────────────────────────────────────────
include(FetchContent)

# JSON
find_package(nlohmann_json CONFIG REQUIRED)

# OpenSSL
find_package(OpenSSL REQUIRED)

# BOOST — IMPORTANT: beast + system + headers
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()
find_package(Boost REQUIRED
    COMPONENTS system headers
)

# JWT-CPP (header-only, resolved via vcpkg)
# Try find_package first (if vcpkg provides a config), fallback to find_path
find_package(jwt-cpp CONFIG QUIET)
if(NOT jwt-cpp_FOUND)
    find_path(JWT_CPP_INCLUDE_DIR "jwt-cpp/jwt.h" REQUIRED)
    add_library(jwt-cpp::jwt-cpp INTERFACE IMPORTED)
    target_include_directories(jwt-cpp::jwt-cpp INTERFACE "${JWT_CPP_INCLUDE_DIR}")
endif()

# MSDFGen (GPU text atlas generation)
find_package(msdfgen CONFIG REQUIRED)

# Googletest (tests only)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
if (WIN32)
    # Disable pthreads on Windows to avoid noisy detection spam
    set(gtest_disable_pthreads ON CACHE BOOL "" FORCE)
endif()
FetchContent_MakeAvailable(googletest)

# Qt6
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Quick Qml QuickWidgets QuickControls2 ShaderTools Svg Test)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# ────────────────────────────────────────────────────────────────
# QML POLICY CLEANUP (kills Qt spam)
# Guard for older Qt (e.g., 6.4) where qt_policy is unavailable.
# ────────────────────────────────────────────────────────────────
if (COMMAND qt_policy)
    qt_policy(SET QTP0001 NEW)
    qt_policy(SET QTP0004 NEW)
endif()

# ────────────────────────────────────────────────────────────────
# SUBDIRECTORIES
# ────────────────────────────────────────────────────────────────
add_subdirectory(libs/core)
add_subdirectory(libs/core/hl)
add_subdirectory(apps/hl-roll)
add_subdirectory(libs/gui)
add_subdirectory(apps/sentinel_gui apps/sentinel-gui)
add_subdirectory(apps/sentinel-server)
add_subdirectory(apps/sentinel-capture)
add_subdirectory(apps/sentinel-roll)
add_subdirectory(apps/sentinel-lab)
add_subdirectory(apps/sentinel-backtest)
enable_testing()
if(APPLE)
    add_test(NAME MacReleaseBuildQueueTests
        COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/release/test_macos_release_build.sh"
                          "${CMAKE_CURRENT_SOURCE_DIR}/scripts/release_macos.sh")
endif()
# Test paths (source tree, scratch roots, helper executables) reach tests at run
# time through ctest ENVIRONMENT and tests/support/TestPaths.hpp, never as compile
# definitions: ccache base_dir rewrites path arguments but not -D values, so an
# absolute path in a definition misses the shared cache in every other checkout.
# Call at the end of a test directory's CMakeLists.txt: every test added in that
# directory gets SENTINEL_SOURCE_DIR. Per-test values (an executable's
# $<TARGET_FILE:...>, a scratch root) are appended next to their add_test.
# A ';' in the source or build path is not supported: it would split the ENVIRONMENT list.
function(sentinel_test_paths)
    get_property(tests DIRECTORY PROPERTY TESTS)
    foreach(test IN LISTS tests)
        set_property(TEST "${test}" APPEND PROPERTY ENVIRONMENT "SENTINEL_SOURCE_DIR=${CMAKE_SOURCE_DIR}")
    endforeach()
endfunction()
add_library(sentinel_recording_oracle STATIC tests/support/servermodel/RecordingPage.cpp)
target_include_directories(sentinel_recording_oracle PUBLIC tests/support)
target_link_libraries(sentinel_recording_oracle PUBLIC sentinel_core)
add_subdirectory(tests/core)
add_subdirectory(tests/marketdata)
add_subdirectory(tests/capture)
add_subdirectory(tests/roller)
add_subdirectory(tests/hl)
add_subdirectory(tests/render)
add_subdirectory(tests/agentapi)
add_subdirectory(tests/trading)
add_subdirectory(tests/servermodel)
add_subdirectory(tests/market_health)
add_subdirectory(tests/fonts)
add_subdirectory(tests/research_ui)
foreach(oracle_test test_recording_page test_heatmap_model test_recording_chunks
                    test_book_recorder test_heatmap_cell_query test_heatmap_source_controller)
    target_link_libraries(${oracle_test} PRIVATE sentinel_recording_oracle)
endforeach()
add_subdirectory(tests/link)  # keep last: its guard scans every executable target (FM-145)

# ────────────────────────────────────────────────────────────────
# LOG
# ────────────────────────────────────────────────────────────────
message(STATUS "=== Sentinel Build Configuration ===")
message(STATUS "Platform: ${SENTINEL_PLATFORM}")
message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")
message(STATUS "C++ Standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "GPU Experimental: ${SENTINEL_USE_GPU}")
message(STATUS "=====================================")
