# SPDX-License-Identifier: GPL-3.0-or-later
#
# Whether the installed Qt can build and run the desktop window. cmake/QtUi.cmake configures this by itself, apart from
# the build: a Qt that wants a newer CMake, or that lacks a file, ends the configure that looks at it.
#
# Writes DSD_QT_UI_REPORT: empty when it can, else what is missing.

cmake_minimum_required(VERSION 3.20)
project(dsd_neo_qt_ui_probe LANGUAGES C CXX)

function(report _text)
    file(WRITE "${DSD_QT_UI_REPORT}" "${_text}")
endfunction()

find_package(Qt6 ${DSD_QT_UI_MINIMUM} QUIET COMPONENTS ${DSD_QT_UI_COMPONENTS})
if(NOT Qt6_FOUND)
    # A folder is kept for a Qt that is new enough and lacks a part; one that is too old is only considered.
    if(NOT Qt6_DIR)
        foreach(_version IN LISTS Qt6_CONSIDERED_VERSIONS)
            if(_version VERSION_LESS DSD_QT_UI_MINIMUM)
                report("Qt ${_version} is older than ${DSD_QT_UI_MINIMUM}")
                return()
            endif()
        endforeach()
        report("no Qt 6 was found")
        return()
    endif()
    set(_absent "")
    foreach(_component IN LISTS DSD_QT_UI_COMPONENTS)
        if(NOT Qt6${_component}_FOUND)
            list(APPEND _absent ${_component})
        endif()
    endforeach()
    string(REPLACE ";" ", " _absent "${_absent}")
    report("this Qt has no ${_absent}")
    return()
endif()

# Parts the tests look for. They may be absent, but a broken one would end the build's configure.
if(BUILD_TESTING)
    find_package(Qt6 QUIET OPTIONAL_COMPONENTS QuickTest GuiPrivate)
endif()

if(IS_ABSOLUTE "${QT6_INSTALL_QML}")
    set(_modules "${QT6_INSTALL_QML}")
else()
    set(_modules "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML}")
endif()
# What the screens import, and what those modules import in their turn: the Basic style, and the file dialog Qt draws
# where the desktop has none of its own.
foreach(
    _module
    IN
    ITEMS
        QtQml
        QtQuick
        QtQuick/Window
        QtQuick/Templates
        QtQuick/Controls
        QtQuick/Controls/impl
        QtQuick/Controls/Basic
        QtQuick/Controls/Basic/impl
        QtQuick/Dialogs
        QtQuick/Dialogs/quickimpl
        QtQuick/Layouts
        Qt/labs/folderlistmodel
)
    if(NOT EXISTS "${_modules}/${_module}/qmldir")
        string(REPLACE "/" "." _module "${_module}")
        report("the QML module ${_module} is not installed")
        return()
    endif()
endforeach()

# The window's program does not link the QML modules in, which a static Qt needs.
get_target_property(_kind Qt6::Core TYPE)
if(_kind STREQUAL "STATIC_LIBRARY")
    report("this Qt is a static one")
    return()
endif()

# Generating this runs Qt's own moc once, and checks what each part brings along.
file(WRITE "${CMAKE_BINARY_DIR}/probe.cpp" "")
add_library(probe STATIC "${CMAKE_BINARY_DIR}/probe.cpp")
set_target_properties(probe PROPERTIES AUTOMOC ON)
foreach(_component IN LISTS DSD_QT_UI_COMPONENTS ITEMS QuickTest GuiPrivate)
    if(TARGET Qt6::${_component})
        target_link_libraries(probe PRIVATE Qt6::${_component})
    endif()
endforeach()
qt_add_resources(probe "probe" PREFIX "/" FILES CMakeLists.txt)
report("")
