# QtTest assertions record failures in QTest, not GoogleTest. In a GoogleTest
# body their early return can silently pass the test.
# Usage: cmake -DSOURCE_DIR=<repo> -P check_qtest_assertions_in_gtest.cmake
if(NOT SOURCE_DIR)
    message(FATAL_ERROR "SOURCE_DIR is required")
endif()

file(GLOB_RECURSE _sources "${SOURCE_DIR}/tests/*.cpp" "${SOURCE_DIR}/tests/*.cc"
     "${SOURCE_DIR}/tests/*.cxx" "${SOURCE_DIR}/tests/*.mm")
set(_checked 0)
set(_offenders "")
foreach(_source IN LISTS _sources)
    file(READ "${_source}" _text)
    if(NOT _text MATCHES "#[ \t]*include[ \t]*[<\"]gtest/" OR
       _text MATCHES "(^|[^A-Za-z0-9_])QTEST_(APPLESS_|GUILESS_)?MAIN[ \t\r\n]*\\(")
        continue()
    endif()
    math(EXPR _checked "${_checked} + 1")
    if(_text MATCHES "(^|[^A-Za-z0-9_])(QTRY_[A-Za-z0-9_]*|QVERIFY[A-Za-z0-9_]*|QCOMPARE[A-Za-z0-9_]*|QFAIL|QSKIP)[ \t\r\n]*\\(")
        file(RELATIVE_PATH _relative "${SOURCE_DIR}" "${_source}")
        list(APPEND _offenders "${_relative}")
    endif()
endforeach()
if(_checked EQUAL 0)
    message(FATAL_ERROR "no GoogleTest sources found under ${SOURCE_DIR}/tests")
endif()
if(_offenders)
    list(JOIN _offenders "\n  " _list)
    message(FATAL_ERROR "QtTest assertion macros in GoogleTest sources:\n  ${_list}")
endif()
message(STATUS "QtTest assertion guard: ${_checked} GoogleTest sources checked")
