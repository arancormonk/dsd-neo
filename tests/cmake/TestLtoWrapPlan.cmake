# SPDX-License-Identifier: GPL-3.0-or-later
#
# Exercises cmake/TestLtoWrap.cmake on a probe project.
#
# The probe registers tests against imported executables, with and without the
# module. Every add_test() line of the two CTestTestfile.cmake files must be the
# same (the replacement passes its arguments through unchanged, including an
# empty one, one holding ';', a quote, an unpaired '[', the words CACHE and
# PARENT_SCOPE, and a tool path holding '=', '[' and ']==]'), and ctest's own
# listing of each build (--show-only=json-v1) must hold DISABLED on exactly the
# tests that run a target linked with the --wrap option outside a generator
# expression, directly or through $<TARGET_FILE:...>: none without the module.
# A library path that merely holds the text --wrap disables nothing. Imported
# executables need no compiler, so this configures on every host, and the
# probe ignores a CMAKE_TOOLCHAIN_FILE the environment names for the build.
#
# Usage:
#   cmake -DDSD_TEST_WORK_DIR=<dir> -DDSD_TEST_GENERATOR=<generator>
#         [-DDSD_TEST_GENERATOR_PLATFORM=<platform>]
#         [-DDSD_TEST_MAKE_PROGRAM=<program>] [-DDSD_TEST_CTEST=<ctest>]
#         -P tests/cmake/TestLtoWrapPlan.cmake

cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_SCRIPT_MODE_FILE)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: must be run via 'cmake -P <script>'"
    )
endif()
if(NOT DSD_TEST_WORK_DIR OR NOT DSD_TEST_GENERATOR)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: DSD_TEST_WORK_DIR and DSD_TEST_GENERATOR are required"
    )
endif()

get_filename_component(_TLWP_SCRIPT_DIR "${CMAKE_SCRIPT_MODE_FILE}" DIRECTORY)
get_filename_component(_TLWP_TESTS_DIR "${_TLWP_SCRIPT_DIR}" DIRECTORY)
get_filename_component(_TLWP_ROOT_DIR "${_TLWP_TESTS_DIR}" DIRECTORY)

# Everything the check writes, and all it removes, sits in a folder of its own
# under DSD_TEST_WORK_DIR.
set(_TLWP_DIR "${DSD_TEST_WORK_DIR}/test_lto_wrap_plan")
set(_TLWP_PROBE "${_TLWP_DIR}/probe")
file(REMOVE_RECURSE "${_TLWP_DIR}")
file(
    WRITE "${_TLWP_PROBE}/CMakeLists.txt"
    [=====[
cmake_minimum_required(VERSION 3.20)
project(dsd_neo_test_lto_wrap_probe NONE)
enable_testing()
if(PROBE_LTO)
    list(APPEND CMAKE_MODULE_PATH "${DSD_NEO_ROOT}/cmake")
    include(TestLtoWrap)
    include(TestLtoWrap)
endif()
foreach(name IN ITEMS wrapped linked linker comma guarded pathy plain)
    add_executable(${name} IMPORTED)
    set_target_properties(
        ${name}
        PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/bin/${name}"
    )
endforeach()
set_target_properties(wrapped PROPERTIES LINK_OPTIONS "-Wl,--wrap=probe_call")
set_target_properties(linked PROPERTIES LINK_LIBRARIES "probe_lib;-Wl,--wrap=probe_call")
set_target_properties(linker PROPERTIES LINK_OPTIONS "LINKER:--wrap=probe_call")
set_target_properties(comma PROPERTIES LINK_OPTIONS "-Wl,--as-needed,--wrap,probe_call")
set_target_properties(guarded PROPERTIES LINK_OPTIONS "$<$<BOOL:0>:-Wl,--wrap=probe_call>")
set_target_properties(pathy PROPERTIES LINK_LIBRARIES "/opt/lib--wrapper/libprobe.so;/opt/rtl:--wrap=x/libprobe.so;-Wl,--as-needed")
set(tool "/tmp/py=3/wr-[bin]==]/python3")
add_test(NAME DIRECT COMMAND wrapped)
add_test(NAME LINKED COMMAND linked --arg)
add_test(NAME DRIVER COMMAND "${tool}" driver.py $<TARGET_FILE:wrapped> "" "a;b" "x\"y" "[unpaired")
add_test(NAME DRIVER_PLAIN COMMAND "${tool}" driver.py $<TARGET_FILE:plain>)
add_test(NAME LINKER COMMAND linker)
add_test(NAME COMMA COMMAND comma)
add_test(NAME GUARDED COMMAND guarded)
add_test(NAME PATHY COMMAND pathy)
add_test(NAME KEYWORDS COMMAND plain CACHE PARENT_SCOPE)
add_test(NAME PLAIN COMMAND plain)
add_test(NAME TOOL_ONLY COMMAND "${tool}" wrapped)
if(PROBE_LTO)
    dsd_neo_test_lto_wrap_apply()
endif()
]=====]
)

set(_TLWP_GENERATOR_ARGS -G "${DSD_TEST_GENERATOR}")
if(DSD_TEST_GENERATOR_PLATFORM)
    list(APPEND _TLWP_GENERATOR_ARGS -A "${DSD_TEST_GENERATOR_PLATFORM}")
endif()
if(DSD_TEST_MAKE_PROGRAM)
    list(
        APPEND _TLWP_GENERATOR_ARGS
        "-DCMAKE_MAKE_PROGRAM=${DSD_TEST_MAKE_PROGRAM}"
    )
endif()

set(_TLWP_CTEST "${DSD_TEST_CTEST}")
if(NOT _TLWP_CTEST)
    get_filename_component(_tlwp_bin "${CMAKE_COMMAND}" DIRECTORY)
    set(_TLWP_CTEST "${_tlwp_bin}/ctest${CMAKE_EXECUTABLE_SUFFIX}")
endif()

foreach(_tlwp_lto IN ITEMS OFF ON)
    set(_tlwp_build "${_TLWP_DIR}/build-lto-${_tlwp_lto}")
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env --unset=CMAKE_TOOLCHAIN_FILE
            "${CMAKE_COMMAND}" -S "${_TLWP_PROBE}" -B "${_tlwp_build}"
            ${_TLWP_GENERATOR_ARGS} "-DPROBE_LTO=${_tlwp_lto}"
            "-DDSD_NEO_ROOT=${_TLWP_ROOT_DIR}" -DCMAKE_CONFIGURATION_TYPES=Debug
        RESULT_VARIABLE _tlwp_rc
        OUTPUT_VARIABLE _tlwp_out
        ERROR_VARIABLE _tlwp_err
    )
    if(NOT _tlwp_rc EQUAL 0)
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: probe configure (LTO ${_tlwp_lto}) failed:\n${_tlwp_out}\n${_tlwp_err}"
        )
    endif()
    set(_tlwp_out_${_tlwp_lto} "${_tlwp_out}")

    # The add_test() lines alone: the header names the build tree, and
    # set_tests_properties() carries the properties and the backtrace of each
    # registration. A multi-config generator indents both inside its
    # configuration branches.
    file(READ "${_tlwp_build}/CTestTestfile.cmake" _tlwp_file)
    string(REGEX REPLACE "(^|\n)[ \t]*#[^\n]*" "" _tlwp_file "${_tlwp_file}")
    string(
        REGEX REPLACE "(^|\n)[ \t]*set_tests_properties\\([^\n]*"
        ""
        _tlwp_file
        "${_tlwp_file}"
    )
    set(_tlwp_tests_${_tlwp_lto} "${_tlwp_file}")

    # The tests ctest lists, and those it holds DISABLED.
    execute_process(
        COMMAND
            "${_TLWP_CTEST}" --test-dir "${_tlwp_build}" -C Debug
            --show-only=json-v1
        RESULT_VARIABLE _tlwp_rc
        OUTPUT_VARIABLE _tlwp_json
        ERROR_VARIABLE _tlwp_err
    )
    if(NOT _tlwp_rc EQUAL 0)
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: ctest --show-only (LTO ${_tlwp_lto}) failed:\n${_tlwp_err}"
        )
    endif()
    set(_tlwp_names "")
    set(_tlwp_disabled "")
    string(JSON _tlwp_count LENGTH "${_tlwp_json}" tests)
    if(_tlwp_count EQUAL 0)
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: ctest lists no test (LTO ${_tlwp_lto}):\n${_tlwp_json}"
        )
    endif()
    math(EXPR _tlwp_last "${_tlwp_count} - 1")
    foreach(_tlwp_i RANGE ${_tlwp_last})
        string(JSON _tlwp_name GET "${_tlwp_json}" tests ${_tlwp_i} name)
        list(APPEND _tlwp_names "${_tlwp_name}")
        string(
            JSON _tlwp_props
            ERROR_VARIABLE _tlwp_no_props
            LENGTH "${_tlwp_json}"
            tests
            ${_tlwp_i}
            properties
        )
        if(_tlwp_no_props OR _tlwp_props EQUAL 0)
            continue()
        endif()
        math(EXPR _tlwp_plast "${_tlwp_props} - 1")
        foreach(_tlwp_j RANGE ${_tlwp_plast})
            string(
                JSON _tlwp_pname
                GET "${_tlwp_json}"
                tests
                ${_tlwp_i}
                properties
                ${_tlwp_j}
                name
            )
            if(_tlwp_pname STREQUAL "DISABLED")
                string(
                    JSON _tlwp_pvalue
                    GET "${_tlwp_json}"
                    tests
                    ${_tlwp_i}
                    properties
                    ${_tlwp_j}
                    value
                )
                if(_tlwp_pvalue)
                    list(APPEND _tlwp_disabled "${_tlwp_name}")
                endif()
            endif()
        endforeach()
    endforeach()
    list(SORT _tlwp_names)
    list(SORT _tlwp_disabled)
    set(_tlwp_names_${_tlwp_lto} "${_tlwp_names}")
    set(_tlwp_disabled_${_tlwp_lto} "${_tlwp_disabled}")
endforeach()

if(NOT _tlwp_tests_OFF STREQUAL _tlwp_tests_ON)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: add_test() registered a different command with the module:\n--- without:\n${_tlwp_tests_OFF}\n--- with:\n${_tlwp_tests_ON}"
    )
endif()
set(_TLWP_ALL
    COMMA
    DIRECT
    DRIVER
    DRIVER_PLAIN
    GUARDED
    KEYWORDS
    LINKED
    LINKER
    PATHY
    PLAIN
    TOOL_ONLY
)
set(_TLWP_WRAPPED
    COMMA
    DIRECT
    DRIVER
    LINKED
    LINKER
)
foreach(_tlwp_lto IN ITEMS OFF ON)
    if(NOT _tlwp_names_${_tlwp_lto} STREQUAL _TLWP_ALL)
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: ctest lists '${_tlwp_names_${_tlwp_lto}}' (LTO ${_tlwp_lto}), not '${_TLWP_ALL}'"
        )
    endif()
endforeach()
if(NOT _tlwp_disabled_OFF STREQUAL "")
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: '${_tlwp_disabled_OFF}' disabled without the module"
    )
endif()
if(NOT _tlwp_disabled_ON STREQUAL _TLWP_WRAPPED)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: the module disabled '${_tlwp_disabled_ON}', not '${_TLWP_WRAPPED}'"
    )
endif()
if(
    NOT _tlwp_out_ON
        MATCHES
        "5 test\\(s\\) that replace calls through --wrap are disabled"
)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: the module did not report 5 disabled tests:\n${_tlwp_out_ON}"
    )
endif()
message(STATUS "TEST_LTO_WRAP_PLAN: passed")
