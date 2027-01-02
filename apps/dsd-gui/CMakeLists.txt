# The desktop window: the shared Qt Quick UI (src/ui/qt) over a decoder that runs in
# this process. Built only with DSD_ENABLE_QT_UI=ON, never for Android, which has its
# own shell (android/). Installed beside dsd-neo, which starts it (apps/dsd-cli/launch_window.h).
find_package(
    Qt6
    ${DSD_QT_UI_MINIMUM}
    REQUIRED
    COMPONENTS Core Gui Network Qml Quick
)

# All but main(), so the tests link what the program is made of.
add_library(dsd-neo_gui STATIC)
target_sources(
    dsd-neo_gui
    PRIVATE
        come_forward.cpp
        console_capture.cpp
        decoder_host_desktop.cpp
        decoder_host_folders.cpp
        end_process.cpp
        engine_run.cpp
        launch_word.cpp
        lists_start.cpp
        notice_folder.cpp
        quit_coordinator.cpp
        quit_signals.cpp
        self_test.cpp
        single_instance.cpp
        startup_message.cpp
        window_place.cpp
)
set_target_properties(dsd-neo_gui PROPERTIES AUTOMOC ON)
target_include_directories(
    dsd-neo_gui
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${PROJECT_SOURCE_DIR}/include
)
# To have the file manager pick a recording out (decoder_host_folders.cpp); a Qt without the module opens the folder. Qt's own
# plugins load it already, so no package gets a new library.
if(UNIX AND NOT APPLE)
    find_package(Qt6 ${DSD_QT_UI_MINIMUM} QUIET OPTIONAL_COMPONENTS DBus)
    if(TARGET Qt6::DBus)
        target_link_libraries(dsd-neo_gui PUBLIC Qt6::DBus)
        target_compile_definitions(dsd-neo_gui PUBLIC DSD_NEO_GUI_DBUS)
    endif()
endif()
target_link_libraries(
    dsd-neo_gui
    PUBLIC dsd-neo_ui_qt Qt6::Network
    PRIVATE
        dsd-neo_warnings
        dsd-neo_engine
        dsd-neo_app_control
        dsd-neo_feature_radio
        dsd-neo_feature_airspy
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
        ${LIBS}
)

add_executable(dsd-neo-gui main.cpp)
qt_add_resources(
    dsd-neo-gui
    "app_icon"
    PREFIX "/dsd-gui"
    FILES dsd-neo.png
)
if(WIN32)
    enable_language(RC)
    target_sources(dsd-neo-gui PRIVATE dsd-neo.rc)
endif()
# On Windows a window program: started from Explorer it opens no console.
# Installed, it still finds a Qt that is outside the system's library folders.
set_target_properties(
    dsd-neo-gui
    PROPERTIES WIN32_EXECUTABLE ON INSTALL_RPATH_USE_LINK_PATH ON
)
target_link_libraries(
    dsd-neo-gui
    PRIVATE
        dsd-neo_warnings
        dsd-neo_gui
        dsd-neo_engine
        dsd-neo_app_control
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
        ${LIBS}
)
target_compile_definitions(
    dsd-neo-gui
    PRIVATE DSD_APP_LIBRARY=${DSD_SHARED_LISTS}
)
target_include_directories(
    dsd-neo-gui
    PRIVATE ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src/ui/qt
)

include(GNUInstallDirs)
install(TARGETS dsd-neo-gui DESTINATION ${CMAKE_INSTALL_BINDIR})
if(UNIX AND NOT APPLE)
    # The entry names the dsd-neo it came with, wherever that is: a desktop's PATH can lack its folder or find another
    # first. Written at install time, when the prefix is final (cmake --install --prefix).
    install(
        CODE
            "set(DSD_NEO_BINDIR \"${CMAKE_INSTALL_BINDIR}\")
             set(DSD_NEO_ENTRY_IN \"${CMAKE_CURRENT_SOURCE_DIR}/dsd-neo.desktop.in\")
             set(DSD_NEO_ENTRY_OUT \"${CMAKE_CURRENT_BINARY_DIR}/dsd-neo.desktop\")"
    )
    install(SCRIPT ${PROJECT_SOURCE_DIR}/cmake/WriteDesktopEntry.cmake)
    install(
        FILES ${CMAKE_CURRENT_BINARY_DIR}/dsd-neo.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
    )
    install(
        FILES dsd-neo.png
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps
    )
endif()
