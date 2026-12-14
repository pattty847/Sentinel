include_guard(GLOBAL)

# A test declares the machine resources it needs right after its add_test():
#   sentinel_test_resources(<test>... RESOURCES <gpu|server|socket>... | none)
#   gpu     a real GPU/QRhi window: RESOURCE_LOCK gpu and the gpu label
#   server  a real listening server or child process: RESOURCE_LOCK server
#   socket  binds or connects a loopback or local socket: the socket label
#   none    reviewed: this test runs a subset of a GPU or server executable that
#           needs no lock; it must stand alone and silences the configure check
# tests/TestResources.cmake turns the declaration into CTest properties and fails
# configure when a test shows a need that it did not declare. Declaring here, not in
# a list elsewhere, keeps a new test from silently running unlocked.
function(sentinel_test_resources)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "" "" "RESOURCES")
    if(NOT ARG_UNPARSED_ARGUMENTS OR NOT ARG_RESOURCES)
        message(FATAL_ERROR "sentinel_test_resources(<test>... RESOURCES <gpu|server|socket>...)")
    endif()
    set(_known gpu server socket none)
    foreach(_resource IN LISTS ARG_RESOURCES)
        if(NOT _resource IN_LIST _known)
            message(FATAL_ERROR "sentinel_test_resources: unknown resource '${_resource}'")
        endif()
    endforeach()
    if("none" IN_LIST ARG_RESOURCES AND NOT ARG_RESOURCES STREQUAL "none")
        message(FATAL_ERROR "sentinel_test_resources: RESOURCES none cannot be combined with another resource")
    endif()
    foreach(_test IN LISTS ARG_UNPARSED_ARGUMENTS)
        if(NOT TEST "${_test}")
            message(FATAL_ERROR "sentinel_test_resources: '${_test}' is not a test of this directory; call it after add_test()")
        endif()
        set_property(TEST "${_test}" PROPERTY SENTINEL_RESOURCES "${ARG_RESOURCES}")
    endforeach()
endfunction()

# CMake does not let a script read a test's command, so add_test() is wrapped to record
# the executable (property SENTINEL_COMMAND) that TestResources.cmake scans for needs.
# The original command stays reachable as _add_test(). Arguments are forwarded in
# bracket quotes so semicolons and empty strings in a test command survive.
function(add_test)
    set(_call "")
    set(_executable "")
    set(_after_command FALSE)
    math(EXPR _last "${ARGC} - 1")
    foreach(_i RANGE ${_last})
        string(APPEND _call " [==[${ARGV${_i}}]==]")
        if(_after_command AND NOT _executable)
            set(_executable "${ARGV${_i}}")
        endif()
        if("${ARGV${_i}}" STREQUAL "COMMAND")
            set(_after_command TRUE)
        endif()
    endforeach()
    cmake_language(EVAL CODE "_add_test(${_call})")
    if("${ARGV0}" STREQUAL "NAME")
        set_property(TEST "${ARGV1}" PROPERTY SENTINEL_COMMAND "${_executable}")
    endif()
endfunction()
