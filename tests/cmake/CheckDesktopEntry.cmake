# SPDX-License-Identifier: GPL-3.0-or-later
#
# The menu entry names the installed program, whatever characters its folder's name has.
# In: DSD_NEO_SOURCE_DIR, DSD_NEO_WORK_DIR.

set(DSD_NEO_ENTRY_IN "${DSD_NEO_SOURCE_DIR}/apps/dsd-gui/dsd-neo.desktop.in")
set(DSD_NEO_ENTRY_OUT "${DSD_NEO_WORK_DIR}/dsd-neo.desktop")

function(check _prefix _bindir _want)
    set(CMAKE_INSTALL_PREFIX "${_prefix}")
    set(DSD_NEO_BINDIR "${_bindir}")
    include("${DSD_NEO_SOURCE_DIR}/cmake/WriteDesktopEntry.cmake")
    file(READ "${DSD_NEO_ENTRY_OUT}" _entry)
    string(FIND "${_entry}" "\nExec=\"${_want}\" --frontend gui\n" _at)
    if(_at EQUAL -1)
        message(
            SEND_ERROR
            "${_prefix} ${_bindir}: no Exec line for ${_want} in\n${_entry}"
        )
    endif()
endfunction()

check("/usr" "bin" "/usr/bin/dsd-neo")
check("/usr" "/opt/bin" "/opt/bin/dsd-neo")
check("/home/a b/.local" "bin" "/home/a b/.local/bin/dsd-neo")
check([[/opt/a$b`c"d%e\f]] "bin" [[/opt/a\\$b\\`c\\"d%%e\\\\f/bin/dsd-neo]])

# A prefix from the current folder: a full path, without that folder where it goes out of it, and through a link as the
# system goes.
file(REMOVE_RECURSE "${DSD_NEO_WORK_DIR}/entry")
file(
    MAKE_DIRECTORY
        "${DSD_NEO_WORK_DIR}/entry/build"
        "${DSD_NEO_WORK_DIR}/entry/installed/bin"
        "${DSD_NEO_WORK_DIR}/entry/real/target"
        "${DSD_NEO_WORK_DIR}/entry/real/dest/bin"
)
file(
    CREATE_LINK
        "${DSD_NEO_WORK_DIR}/entry/real/target"
        "${DSD_NEO_WORK_DIR}/entry/build/jump"
    SYMBOLIC
)
set(_cases "../installed=/entry/installed" "../staged=/entry/staged")
if(POLICY CMP0152)
    list(APPEND _cases "jump/../dest=/entry/real/dest")
endif()
foreach(_case IN LISTS _cases)
    string(REGEX MATCH "^(.*)=(.*)$" _ "${_case}")
    set(_where "${CMAKE_MATCH_2}")
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -D "CMAKE_INSTALL_PREFIX=${CMAKE_MATCH_1}" -D
            DSD_NEO_BINDIR=bin -D "DSD_NEO_ENTRY_IN=${DSD_NEO_ENTRY_IN}" -D
            "DSD_NEO_ENTRY_OUT=${DSD_NEO_ENTRY_OUT}" -P
            "${DSD_NEO_SOURCE_DIR}/cmake/WriteDesktopEntry.cmake"
        WORKING_DIRECTORY "${DSD_NEO_WORK_DIR}/entry/build"
        COMMAND_ERROR_IS_FATAL ANY
    )
    file(READ "${DSD_NEO_ENTRY_OUT}" _entry)
    if(
        NOT _entry
            MATCHES
            "\nExec=\"/[^\n]*${_where}/bin/dsd-neo\" --frontend gui\n"
        OR _entry MATCHES "/\\.\\./"
    )
        message(SEND_ERROR "${_case}: not in\n${_entry}")
    endif()
endforeach()
