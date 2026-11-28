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
# In such a build (_DSD_TEST_LTO_BUILD in tests/CMakeLists.txt: fail-safe, any
# configuration's LTO request or -flto flag sets it), tests/CMakeLists.txt
# replaces add_test() with one that forwards every argument unchanged and calls
# dsd_neo_test_lto_wrap_record(), which notes the targets the test runs: its
# first COMMAND word when that names a target, and every $<TARGET_FILE:...> in
# its arguments (a driver script's executable). dsd_neo_test_lto_wrap_apply(),
# called last in the directory, marks DISABLED every test that runs a target
# whose own LINK_OPTIONS or LINK_LIBRARIES carry --wrap outside a generator
# expression: ctest lists it as not run and does not fail. A target whose
# --wrap options are a generator expression (dsd_neo_test_wrap_condition())
# drops them in an LTO configuration itself and keeps running. No preset or CI
# job builds the tests with LTO; a distribution package built with -flto in its
# flags and its test step is the case this covers.

function(dsd_neo_test_lto_wrap_record)
    cmake_parse_arguments(_rec "" "NAME" "COMMAND" ${ARGN})
    if(NOT _rec_NAME OR NOT _rec_COMMAND)
        return()
    endif()
    set(_targets "")
    list(GET _rec_COMMAND 0 _first)
    if(NOT _first MATCHES "^\\$<")
        list(APPEND _targets "${_first}")
    endif()
    foreach(_arg IN LISTS ARGN)
        string(REGEX MATCHALL "\\$<TARGET_FILE:[^>]+>" _files "${_arg}")
        foreach(_file IN LISTS _files)
            string(
                REGEX REPLACE "^\\$<TARGET_FILE:([^>]+)>$"
                "\\1"
                _target
                "${_file}"
            )
            list(APPEND _targets "${_target}")
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _targets)
    list(JOIN _targets "," _joined)
    set_property(
        DIRECTORY
        APPEND
        PROPERTY DSD_NEO_TEST_LTO_WRAP_RECORDS "${_rec_NAME}=${_joined}"
    )
endfunction()

# Whether @p target links --wrap outside a generator expression.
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
            if(_item MATCHES "--wrap" AND NOT _item MATCHES "^\\$<")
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
        string(FIND "${_record}" "=" _eq REVERSE)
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
