include_guard(GLOBAL)

# A test declares the machine resources it needs right after its add_test():
#   sentinel_test_resources(<test>... TARGET <executable target> RESOURCES <gpu|server|socket>... | none)
#   gpu     a real GPU/QRhi window: RESOURCE_LOCK gpu and the gpu label
#   server  the suite starts a real SentinelStreamServer listener: RESOURCE_LOCK server
#   socket  binds or connects a loopback or local socket: the socket label
#   none    reviewed: this test runs a subset of a GPU or server executable that needs no
#           lock. It must stand alone and carry a one-line reason comment at the call site.
# tests/TestResources.cmake turns the declarations into CTest properties and fails
# configure when an executable whose own sources need gpu or server has no declaration
# that gives it that resource. Declaring here, not in a list elsewhere, keeps a new
# test executable from silently running unlocked.
#
# Known limits of that check (it reads only the executable's own .cpp files):
#   - A need that lives only in a header or a linked library is invisible.
#   - Only executables named test_* are checked for a missing declaration.
#   - RESOURCES none switches the check off for that test.
#   - A new test that reuses an executable some other test already declares escapes
#     if it is never declared itself, because CMake cannot say which executable a
#     test runs. Declare every test that runs a gpu or server executable.
function(sentinel_test_resources)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "" "TARGET" "RESOURCES")
    if(NOT ARG_UNPARSED_ARGUMENTS OR NOT ARG_TARGET OR NOT ARG_RESOURCES)
        message(FATAL_ERROR "sentinel_test_resources(<test>... TARGET <exe> RESOURCES <gpu|server|socket>... | none)")
    endif()
    if(NOT TARGET "${ARG_TARGET}")
        message(FATAL_ERROR "sentinel_test_resources: '${ARG_TARGET}' is not a target; declare it after add_executable()")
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
        set_property(TEST "${_test}" PROPERTY SENTINEL_TARGET "${ARG_TARGET}")
    endforeach()
    set_property(GLOBAL APPEND PROPERTY SENTINEL_DECLARED_TARGETS "${ARG_TARGET}")
    foreach(_resource IN LISTS ARG_RESOURCES)
        set_property(GLOBAL APPEND PROPERTY SENTINEL_DECLARED_${ARG_TARGET} "${_resource}")
    endforeach()
endfunction()
