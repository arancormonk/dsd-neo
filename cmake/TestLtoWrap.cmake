# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests that replace a library call through GNU ld --wrap, disabled in a test
# build that may use link-time optimization.
#
# --wrap redirects only the calls the linker resolves itself. With LTO the
# library objects reach the link as compiler IR, and a call inlined or resolved
# inside the optimized program never meets the wrap: the test runs the real
# function where it meant its double. YSF_DCH_DECODE then read dibits through a
# buffer its double never needed and crashed; 41 such tests failed in a
# Release LTO test build, and the others passed only where nothing happened to
# be inlined across a wrapped call.
#
# tests/CMakeLists.txt includes this file only in such a build
# (_DSD_TEST_LTO_BUILD there: fail-safe, any configuration's LTO request or
# -flto flag sets it). Including it replaces add_test() for the rest of the
# project with one that passes every argument to the built-in unchanged and
# notes the targets the test runs: its first COMMAND word when that is a
# plain target name, and every $<TARGET_FILE:...> in its arguments (the
# executable a driver script runs). An interpreter or tool path is no target
# and is not noted. dsd_neo_test_lto_wrap_apply(), called last in the
# directory, marks DISABLED every test that runs a target whose own
# LINK_OPTIONS or LINK_LIBRARIES carry --wrap outside a generator expression:
# ctest lists it as not run and does not fail. A target whose --wrap options
# are a generator expression (dsd_neo_test_wrap_condition()) drops them in an
# LTO configuration itself and keeps running. No preset or CI job builds the
# tests with LTO; a distribution package built with -flto in its flags and its
# test step is the case this covers. TEST_LTO_WRAP_PLAN
# (tests/cmake/TestLtoWrapPlan.cmake) configures a probe project with and
# without it.

# A second definition of add_test() would make _add_test() name the first one
# and recurse.
include_guard(GLOBAL)

# Target and test names the record can carry: no list, record or genex
# separator.
set(_DSD_NEO_TEST_LTO_WRAP_TOKEN "[A-Za-z0-9_.+-]+")

# Each argument reaches the built-in as a quoted reference to ARGV<n>, which
# expands to the argument as it was given: an empty one, one holding ';', a
# square bracket or a quote included.
function(add_test)
    set(_forward "")
    foreach(_index RANGE 1 ${ARGC})
        math(EXPR _arg "${_index} - 1")
        string(APPEND _forward " \"\${ARGV${_arg}}\"")
    endforeach()
    cmake_language(EVAL CODE "_add_test(${_forward})")
    cmake_language(EVAL CODE "dsd_neo_test_lto_wrap_record(${_forward})")
endfunction()

# Notes the targets an add_test(NAME ... COMMAND ...) call runs. Reads its
# arguments one at a time, never as a list, so a path holding '[' or ';' in
# one of them cannot run into the next.
function(dsd_neo_test_lto_wrap_record)
    set(_name "")
    set(_targets "")
    set(_after "")
    set(_seen_command FALSE)
    foreach(_index RANGE 1 ${ARGC})
        math(EXPR _arg "${_index} - 1")
        # string(CONCAT) copies any value; set() would take an argument
        # such as CACHE or PARENT_SCOPE as its own keyword.
        string(CONCAT _value "${ARGV${_arg}}")
        if(_after STREQUAL "NAME")
            string(CONCAT _name "${_value}")
        elseif(
            _after STREQUAL "COMMAND" AND
            _value MATCHES "^${_DSD_NEO_TEST_LTO_WRAP_TOKEN}$"
        )
            list(APPEND _targets "${_value}")
        endif()
        set(_after "")
        if(_value STREQUAL "NAME" AND _name STREQUAL "")
            set(_after NAME)
        elseif(_value STREQUAL "COMMAND" AND NOT _seen_command)
            set(_after COMMAND)
            set(_seen_command TRUE)
        endif()
        string(
            REGEX MATCHALL "\\$<TARGET_FILE:${_DSD_NEO_TEST_LTO_WRAP_TOKEN}>"
            _files
            "${_value}"
        )
        foreach(_file IN LISTS _files)
            string(
                REGEX REPLACE "^\\$<TARGET_FILE:(.*)>$"
                "\\1"
                _target
                "${_file}"
            )
            list(APPEND _targets "${_target}")
        endforeach()
    endforeach()
    if(_name STREQUAL "" OR NOT _targets)
        return()
    endif()
    if(NOT _name MATCHES "^${_DSD_NEO_TEST_LTO_WRAP_TOKEN}$")
        message(
            FATAL_ERROR
            "add_test(): test '${_name}' cannot be checked for --wrap in a build that may use LTO: name it with letters, digits and _.+- only"
        )
    endif()
    list(REMOVE_DUPLICATES _targets)
    list(JOIN _targets "," _joined)
    set_property(
        DIRECTORY
        APPEND
        PROPERTY DSD_NEO_TEST_LTO_WRAP_RECORDS "${_name}=${_joined}"
    )
endfunction()

# Whether @p target links --wrap outside a generator expression: the option
# itself: an item that starts as a linker option (--wrap..., -Wl,... or
# LINKER:...) with --wrap among its comma-separated arguments. A library path
# starts as no option, so one holding the text (.../x--wrapper/,
# .../rtl:--wrap=x/) never counts, and neither does a generator expression
# ($<...>).
function(_dsd_neo_test_target_wraps target out_var)
    set(${out_var} FALSE PARENT_SCOPE)
    if(NOT TARGET "${target}")
        return()
    endif()
    get_target_property(_type "${target}" TYPE)
    if(NOT _type STREQUAL "EXECUTABLE")
        return()
    endif()
    foreach(_prop IN ITEMS LINK_OPTIONS LINK_LIBRARIES)
        get_target_property(_items "${target}" ${_prop})
        if(NOT _items)
            continue()
        endif()
        foreach(_item IN LISTS _items)
            if(_item MATCHES "^(--wrap|(-Wl,|LINKER:)([^,]*,)*--wrap)([=,]|$)")
                set(${out_var} TRUE PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endforeach()
endfunction()

function(dsd_neo_test_lto_wrap_apply)
    get_property(_records DIRECTORY PROPERTY DSD_NEO_TEST_LTO_WRAP_RECORDS)
    set(_disabled 0)
    foreach(_record IN LISTS _records)
        string(FIND "${_record}" "=" _eq)
        string(SUBSTRING "${_record}" 0 ${_eq} _test)
        math(EXPR _from "${_eq} + 1")
        string(SUBSTRING "${_record}" ${_from} -1 _joined)
        string(REPLACE "," ";" _targets "${_joined}")
        foreach(_target IN LISTS _targets)
            _dsd_neo_test_target_wraps("${_target}" _wraps)
            if(_wraps)
                set_tests_properties("${_test}" PROPERTIES DISABLED TRUE)
                math(EXPR _disabled "${_disabled} + 1")
                break()
            endif()
        endforeach()
    endforeach()
    message(
        STATUS
        "Test build may use LTO: ${_disabled} test(s) that replace calls through --wrap are disabled"
    )
endfunction()
