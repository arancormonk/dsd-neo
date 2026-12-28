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
    string(FIND "${_entry}" "\nExec=\"${_want}\" --gui\n" _at)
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

# A prefix from the current folder, whose own name can need escaping too.
set(CMAKE_INSTALL_PREFIX ".")
set(DSD_NEO_BINDIR "bin")
include("${DSD_NEO_SOURCE_DIR}/cmake/WriteDesktopEntry.cmake")
file(READ "${DSD_NEO_ENTRY_OUT}" _entry)
if(NOT _entry MATCHES "\nExec=\"/[^\n]*/bin/dsd-neo\" --gui\n")
    message(
        SEND_ERROR
        "a prefix from the current folder: no full path in\n${_entry}"
    )
endif()
