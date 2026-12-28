# SPDX-License-Identifier: GPL-3.0-or-later
#
# Whether this build has the Qt Quick frontend and, off Android, the desktop window (apps/dsd-gui).
#
# DSD_ENABLE_QT_UI is AUTO, ON or OFF in the cache. From here on it is a plain ON or OFF, in a variable of the same name
# that covers the cache's, so the rest of the build asks one question. AUTO builds the window where the Qt it needs is
# complete: the version Main.qml needs, every component linked, and the QML modules it imports, which distributions
# package apart from the libraries and which are otherwise missed only when the window opens.

set(DSD_ENABLE_QT_UI
    "AUTO"
    CACHE STRING
    "Build the Qt Quick frontend and the desktop window: AUTO (when Qt 6.9 or newer is complete), ON or OFF"
)
set_property(CACHE DSD_ENABLE_QT_UI PROPERTY STRINGS AUTO ON OFF)

# SafeArea, which Main.qml uses, came with this one.
set(DSD_QT_UI_MINIMUM 6.9)

# Sets _out to why AUTO cannot build the window, empty when it can.
function(_dsd_qt_ui_missing _out)
    if(ANDROID)
        set(${_out} "Android builds ask for it" PARENT_SCOPE)
        return()
    endif()
    set(_components
        Core
        Gui
        Network
        Qml
        Quick
        QuickControls2
        QuickDialogs2
    )
    if(BUILD_TESTING)
        list(APPEND _components Test)
    endif()
    find_package(Qt6 ${DSD_QT_UI_MINIMUM} QUIET COMPONENTS ${_components})
    if(NOT Qt6_FOUND)
        if(Qt6_CONSIDERED_VERSIONS)
            list(GET Qt6_CONSIDERED_VERSIONS 0 _found)
            if(_found VERSION_LESS DSD_QT_UI_MINIMUM)
                set(${_out}
                    "Qt ${_found} is older than ${DSD_QT_UI_MINIMUM}"
                    PARENT_SCOPE
                )
                return()
            endif()
        endif()
        if(NOT Qt6_CONSIDERED_VERSIONS AND NOT Qt6_DIR)
            set(${_out} "no Qt 6 was found" PARENT_SCOPE)
            return()
        endif()
        set(_absent "")
        foreach(_component IN LISTS _components)
            if(NOT Qt6${_component}_FOUND)
                list(APPEND _absent ${_component})
            endif()
        endforeach()
        string(REPLACE ";" ", " _absent "${_absent}")
        set(${_out} "this Qt has no ${_absent}" PARENT_SCOPE)
        return()
    endif()
    if(IS_ABSOLUTE "${QT6_INSTALL_QML}")
        set(_modules "${QT6_INSTALL_QML}")
    else()
        set(_modules "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML}")
    endif()
    foreach(
        _module
        IN
        ITEMS
            QtQuick
            QtQuick/Window
            QtQuick/Templates
            QtQuick/Controls
            QtQuick/Controls/Basic
            QtQuick/Dialogs
    )
        if(NOT EXISTS "${_modules}/${_module}/qmldir")
            string(REPLACE "/" "." _module "${_module}")
            set(${_out}
                "the QML module ${_module} is not installed"
                PARENT_SCOPE
            )
            return()
        endif()
    endforeach()
    set(${_out} "" PARENT_SCOPE)
endfunction()

string(TOUPPER "${DSD_ENABLE_QT_UI}" _dsd_qt_ui_asked)
if(_dsd_qt_ui_asked STREQUAL "AUTO")
    _dsd_qt_ui_missing(_dsd_qt_ui_missing_part)
    if(_dsd_qt_ui_missing_part STREQUAL "")
        set(DSD_ENABLE_QT_UI ON)
        message(STATUS "Desktop window (dsd-neo-gui): ON")
    else()
        set(DSD_ENABLE_QT_UI OFF)
        message(
            STATUS
            "Desktop window (dsd-neo-gui): OFF, ${_dsd_qt_ui_missing_part}"
        )
    endif()
elseif(_dsd_qt_ui_asked MATCHES "^(ON|TRUE|YES|Y|1)$")
    set(DSD_ENABLE_QT_UI ON)
elseif(_dsd_qt_ui_asked MATCHES "^(OFF|FALSE|NO|N|0|)$")
    set(DSD_ENABLE_QT_UI OFF)
else()
    message(
        FATAL_ERROR
        "DSD_ENABLE_QT_UI is AUTO, ON or OFF, not ${DSD_ENABLE_QT_UI}"
    )
endif()
