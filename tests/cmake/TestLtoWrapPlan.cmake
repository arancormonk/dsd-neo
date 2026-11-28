# SPDX-License-Identifier: GPL-3.0-or-later
#
# Exercises cmake/TestLtoWrap.cmake on a probe project.
#
# The probe registers tests against imported executables, with and without the
# module, and the check compares the two CTestTestfile.cmake files: every
# add_test() line must be the same (the replacement passes its arguments
# through unchanged, including an empty one, one holding ';', a quote, an
# unpaired '[' and a tool path holding '=', '[' and ']==]'), and exactly the
# tests that run a target linked with --wrap outside a generator expression,
# directly or through $<TARGET_FILE:...>, are DISABLED in the build with it.
# Imported executables need no compiler, so this configures on every host.
#
# Usage:
#   cmake -DDSD_TEST_WORK_DIR=<dir> -DDSD_TEST_GENERATOR=<generator>
#         [-DDSD_TEST_GENERATOR_PLATFORM=<platform>]
#         [-DDSD_TEST_MAKE_PROGRAM=<program>] -P tests/cmake/TestLtoWrapPlan.cmake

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

set(_TLWP_PROBE "${DSD_TEST_WORK_DIR}/probe")
file(REMOVE_RECURSE "${DSD_TEST_WORK_DIR}")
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
foreach(name IN ITEMS wrapped linked guarded plain)
    add_executable(${name} IMPORTED)
    set_target_properties(
        ${name}
        PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/bin/${name}"
    )
endforeach()
set_target_properties(wrapped PROPERTIES LINK_OPTIONS "-Wl,--wrap=probe_call")
set_target_properties(linked PROPERTIES LINK_LIBRARIES "probe_lib;-Wl,--wrap=probe_call")
set_target_properties(guarded PROPERTIES LINK_OPTIONS "$<$<BOOL:0>:-Wl,--wrap=probe_call>")
set(tool "/tmp/py=3/wr-[bin]==]/python3")
add_test(NAME DIRECT COMMAND wrapped)
add_test(NAME LINKED COMMAND linked --arg)
add_test(NAME DRIVER COMMAND "${tool}" driver.py $<TARGET_FILE:wrapped> "" "a;b" "x\"y" "[unpaired")
add_test(NAME DRIVER_PLAIN COMMAND "${tool}" driver.py $<TARGET_FILE:plain>)
add_test(NAME GUARDED COMMAND guarded)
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

foreach(_tlwp_lto IN ITEMS OFF ON)
    set(_tlwp_build "${DSD_TEST_WORK_DIR}/build-lto-${_tlwp_lto}")
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -S "${_TLWP_PROBE}" -B "${_tlwp_build}"
            ${_TLWP_GENERATOR_ARGS} "-DPROBE_LTO=${_tlwp_lto}"
            "-DDSD_NEO_ROOT=${_TLWP_ROOT_DIR}"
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
    file(READ "${_tlwp_build}/CTestTestfile.cmake" _tlwp_file)
    set(_tlwp_text_${_tlwp_lto} "${_tlwp_file}")
    set(_tlwp_out_${_tlwp_lto} "${_tlwp_out}")
    # The add_test() lines alone: the header names the build tree, and
    # set_tests_properties() carries the backtrace of each registration.
    string(REGEX REPLACE "(^|\n)#[^\n]*" "" _tlwp_file "${_tlwp_file}")
    string(
        REGEX REPLACE "(^|\n)set_tests_properties\\([^\n]*"
        ""
        _tlwp_file
        "${_tlwp_file}"
    )
    set(_tlwp_tests_${_tlwp_lto} "${_tlwp_file}")
endforeach()

# A test name in CTestTestfile.cmake: quoted, or a bracket argument (the form
# differs between CMake versions).
set(_TLWP_OPEN "(\"|\\[=*\\[)")
set(_TLWP_CLOSE "(\"|\\]=*\\])")

if(NOT _tlwp_tests_OFF STREQUAL _tlwp_tests_ON)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: add_test() registered a different command with the module:\n--- without:\n${_tlwp_tests_OFF}\n--- with:\n${_tlwp_tests_ON}"
    )
endif()
if(NOT _tlwp_tests_ON MATCHES "add_test\\(${_TLWP_OPEN}DRIVER${_TLWP_CLOSE} ")
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: the probe registered no DRIVER test:\n${_tlwp_text_ON}"
    )
endif()
if(_tlwp_text_OFF MATCHES "DISABLED")
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: a test is disabled without the module:\n${_tlwp_text_OFF}"
    )
endif()

foreach(_tlwp_test IN ITEMS DIRECT LINKED DRIVER)
    if(
        NOT _tlwp_text_ON
            MATCHES
            "\nset_tests_properties\\(${_TLWP_OPEN}${_tlwp_test}${_TLWP_CLOSE} [^\n]*DISABLED \"TRUE\""
    )
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: ${_tlwp_test} runs a --wrap target and is not disabled:\n${_tlwp_text_ON}"
        )
    endif()
endforeach()
foreach(_tlwp_test IN ITEMS DRIVER_PLAIN GUARDED PLAIN TOOL_ONLY)
    if(
        _tlwp_text_ON
            MATCHES
            "\nset_tests_properties\\(${_TLWP_OPEN}${_tlwp_test}${_TLWP_CLOSE} [^\n]*DISABLED"
    )
        message(
            FATAL_ERROR
            "TEST_LTO_WRAP_PLAN: ${_tlwp_test} is disabled but runs no --wrap target:\n${_tlwp_text_ON}"
        )
    endif()
endforeach()
if(
    NOT _tlwp_out_ON
        MATCHES
        "3 test\\(s\\) that replace calls through --wrap are disabled"
)
    message(
        FATAL_ERROR
        "TEST_LTO_WRAP_PLAN: the module did not report 3 disabled tests:\n${_tlwp_out_ON}"
    )
endif()
message(STATUS "TEST_LTO_WRAP_PLAN: passed")
