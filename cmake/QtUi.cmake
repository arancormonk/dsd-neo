# SPDX-License-Identifier: GPL-3.0-or-later
#
# Whether this build has the Qt Quick frontend and, off Android, the desktop window (apps/dsd-gui).
#
# DSD_ENABLE_QT_UI is AUTO, ON or OFF in the cache. From here on it is a plain ON or OFF, in a variable of the same name
# that covers the cache's, so the rest of the build asks one question. AUTO builds the window where the installed Qt can
# build and run it, and never stops a configure.
#
# DSD_ENABLE_QT_UI_DEFAULT is the value a new build directory starts with. The presets set that one: a preset's own value
# for DSD_ENABLE_QT_UI would replace the one chosen for the directory each time the preset is configured again.

# A parent project's own variable. Creating the cache entry removes it (CMP0126), on the first configure alone.
if(DEFINED DSD_ENABLE_QT_UI)
    set(_dsd_qt_ui_asked "${DSD_ENABLE_QT_UI}")
elseif(DEFINED DSD_ENABLE_QT_UI_DEFAULT)
    set(_dsd_qt_ui_asked "${DSD_ENABLE_QT_UI_DEFAULT}")
else()
    set(_dsd_qt_ui_asked "AUTO")
endif()
set(DSD_ENABLE_QT_UI
    "${_dsd_qt_ui_asked}"
    CACHE STRING
    "Build the Qt Quick frontend and the desktop window: AUTO (when Qt 6.10 or newer is complete), ON or OFF"
)
set_property(CACHE DSD_ENABLE_QT_UI PROPERTY STRINGS AUTO ON OFF)

# The oldest the Qt tests pass with. The screens load on 6.9 (SafeArea), with binding loops and a crash in accessibility.
set(DSD_QT_UI_MINIMUM 6.10)

# Sets _out to why AUTO leaves the window out, empty when it can be built. Asks in a configure of its own, new each time:
# Qt's package files can end the configure that reads them, and leave what they found in its cache.
function(_dsd_qt_ui_missing _out)
    if(CMAKE_CROSSCOMPILING)
        set(${_out} "a cross build has to ask for it" PARENT_SCOPE)
        return()
    endif()
    set(DSD_QT_UI_COMPONENTS
        Core
        Gui
        Network
        Qml
        Quick
        QuickControls2
        QuickDialogs2
    )
    if(BUILD_TESTING)
        list(APPEND DSD_QT_UI_COMPONENTS Test)
    endif()
    set(_folder "${CMAKE_BINARY_DIR}/CMakeFiles/dsd-neo-qt-ui")
    set(DSD_QT_UI_REPORT "${_folder}/report.txt")
    file(REMOVE_RECURSE "${_folder}")
    # Where and how the build itself will look: the parts it found before included, and those it was told to do without.
    get_cmake_property(_found_before CACHE_VARIABLES)
    list(FILTER _found_before INCLUDE REGEX "^Qt6.*_DIR$")
    set(_disabled CMAKE_DISABLE_FIND_PACKAGE_Qt6)
    foreach(_component IN LISTS DSD_QT_UI_COMPONENTS)
        list(APPEND _disabled CMAKE_DISABLE_FIND_PACKAGE_Qt6${_component})
    endforeach()
    set(_settings "")
    foreach(
        _name
        IN
        LISTS _found_before _disabled
        ITEMS
            BUILD_TESTING
            CMAKE_APPBUNDLE_PATH
            CMAKE_BUILD_TYPE
            CMAKE_CXX_COMPILER
            CMAKE_CXX_FLAGS
            CMAKE_C_COMPILER
            CMAKE_C_FLAGS
            CMAKE_EXE_LINKER_FLAGS
            CMAKE_FIND_ROOT_PATH
            CMAKE_FIND_ROOT_PATH_MODE_PACKAGE
            CMAKE_FIND_USE_CMAKE_ENVIRONMENT_PATH
            CMAKE_FIND_USE_CMAKE_SYSTEM_PATH
            CMAKE_FIND_USE_PACKAGE_REGISTRY
            CMAKE_FIND_USE_PACKAGE_ROOT_PATH
            CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH
            CMAKE_FRAMEWORK_PATH
            CMAKE_IGNORE_PATH
            CMAKE_IGNORE_PREFIX_PATH
            CMAKE_INSTALL_PREFIX
            CMAKE_MAKE_PROGRAM
            CMAKE_OSX_ARCHITECTURES
            CMAKE_OSX_DEPLOYMENT_TARGET
            CMAKE_OSX_SYSROOT
            CMAKE_PREFIX_PATH
            CMAKE_SYSROOT
            CMAKE_SYSTEM_PREFIX_PATH
            DSD_QT_UI_COMPONENTS
            DSD_QT_UI_MINIMUM
            DSD_QT_UI_REPORT
            QT_DIR
            Qt6_DIR
            Qt6_ROOT
    )
        if(DEFINED ${_name} AND NOT "${${_name}}" MATCHES "-NOTFOUND$")
            # Any character a path can hold.
            string(REGEX REPLACE "([\\\"$])" "\\\\\\1" _value "${${_name}}")
            string(
                APPEND _settings
                "set(${_name} \"${_value}\" CACHE STRING \"\")\n"
            )
        endif()
    endforeach()
    file(WRITE "${_folder}/settings.cmake" "${_settings}")
    set(_generator -G "${CMAKE_GENERATOR}")
    if(CMAKE_GENERATOR_PLATFORM)
        list(APPEND _generator -A "${CMAKE_GENERATOR_PLATFORM}")
    endif()
    if(CMAKE_GENERATOR_TOOLSET)
        list(APPEND _generator -T "${CMAKE_GENERATOR_TOOLSET}")
    endif()
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" ${_generator} -C "${_folder}/settings.cmake" -S
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/qt_ui_probe" -B
            "${_folder}/build"
        OUTPUT_FILE "${_folder}/log.txt"
        ERROR_FILE "${_folder}/log.txt"
        RESULT_VARIABLE _failed
    )
    # What it says counts even when the generation after it fails.
    if(EXISTS "${DSD_QT_UI_REPORT}")
        file(READ "${DSD_QT_UI_REPORT}" _reason)
        if(NOT _reason STREQUAL "" OR _failed EQUAL 0)
            set(${_out} "${_reason}" PARENT_SCOPE)
            return()
        endif()
    endif()
    set(${_out}
        "the installed Qt cannot be used, see ${_folder}/log.txt"
        PARENT_SCOPE
    )
endfunction()

string(TOUPPER "${_dsd_qt_ui_asked}" _dsd_qt_ui_asked)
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
        "DSD_ENABLE_QT_UI is AUTO, ON or OFF, not ${_dsd_qt_ui_asked}"
    )
endif()
