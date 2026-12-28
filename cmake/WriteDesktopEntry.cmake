# SPDX-License-Identifier: GPL-3.0-or-later
#
# Writes the desktop window's menu entry for the dsd-neo it is installed with, at install time.
#
# In: CMAKE_INSTALL_PREFIX, DSD_NEO_BINDIR (relative to it, or absolute), DSD_NEO_ENTRY_IN, DSD_NEO_ENTRY_OUT.

set(_program "${DSD_NEO_BINDIR}")
if(NOT IS_ABSOLUTE "${_program}")
    set(_program "${CMAKE_INSTALL_PREFIX}/${_program}")
endif()
# A prefix can be given from the current folder (cmake --install --prefix .). Not tidied: ".." after a link depends on it.
if(NOT IS_ABSOLUTE "${_program}")
    set(_program "${CMAKE_CURRENT_BINARY_DIR}/${_program}")
endif()
string(APPEND _program "/dsd-neo")

# The Desktop Entry Specification, "The Exec key": in a quoted argument a backslash goes before each of these four, a
# percent sign is doubled, and then every backslash is doubled once more, as in any string of the file.
string(REGEX REPLACE "([\"`$\\])" "\\\\\\1" _program "${_program}")
string(REPLACE "%" "%%" _program "${_program}")
string(REPLACE "\\" "\\\\" DSD_NEO_EXECUTABLE "${_program}")

configure_file("${DSD_NEO_ENTRY_IN}" "${DSD_NEO_ENTRY_OUT}" @ONLY)
