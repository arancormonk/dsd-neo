add_executable(dsd-neo)

target_sources(
    dsd-neo
    PRIVATE
        main.c
        frontend.c
        launch_rule.c
        start_options.c
        start_prompt.cpp
        start_session.cpp
        storage_limit.c
)
if(WIN32)
    target_sources(dsd-neo PRIVATE launch_window_win32.c)
    target_link_libraries(dsd-neo PRIVATE user32)
else()
    target_sources(dsd-neo PRIVATE launch_window_posix.c)
    if(APPLE)
        target_link_libraries(dsd-neo PRIVATE "-framework Security")
    endif()
endif()

# Link against modular libraries
target_link_libraries(
    dsd-neo
    PRIVATE
        dsd-neo_library
        dsd-neo_app_control
        dsd-neo_engine
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
        ${LIBS}
)

if(DSD_ENABLE_API)
    target_compile_definitions(dsd-neo PRIVATE DSD_CLI_HAS_API=1)
    target_link_libraries(dsd-neo PRIVATE dsd-neo_api)
else()
    target_compile_definitions(dsd-neo PRIVATE DSD_CLI_HAS_API=0)
endif()

if(DSD_ENABLE_TERMINAL_UI)
    target_compile_definitions(dsd-neo PRIVATE DSD_CLI_HAS_TERMINAL_UI=1)
    target_include_directories(
        dsd-neo
        PRIVATE ${PROJECT_SOURCE_DIR}/src/ui/terminal
    )
    target_link_libraries(dsd-neo PRIVATE dsd-neo_ui_terminal)
else()
    target_compile_definitions(dsd-neo PRIVATE DSD_CLI_HAS_TERMINAL_UI=0)
endif()

# Target include directories (prefer target-scoped over global)
target_include_directories(dsd-neo SYSTEM PRIVATE ${_PUBLIC_INCLUDES})
target_include_directories(dsd-neo PRIVATE "${PROJECT_SOURCE_DIR}/include")
if(RTLSDR_FOUND)
    target_include_directories(dsd-neo SYSTEM PRIVATE ${RTLSDR_INCLUDE_DIRS})
endif()
if(CODEC2_FOUND)
    target_include_directories(dsd-neo SYSTEM PRIVATE ${CODEC2_INCLUDE_DIRS})
endif()

target_link_libraries(dsd-neo PRIVATE dsd-neo_warnings)

if(BUILD_TESTING)
    add_test(
        NAME CLI_HELP_SMOKE
        COMMAND
            ${CMAKE_COMMAND} -D DSD_NEO_CLI=$<TARGET_FILE:dsd-neo> -D
            DSD_NEO_CLI_SMOKE_MODE=help -P
            ${PROJECT_SOURCE_DIR}/tests/cmake/RunCliSmoke.cmake
    )

    add_test(
        NAME CLI_INVALID_OPTION_SMOKE
        COMMAND
            ${CMAKE_COMMAND} -D DSD_NEO_CLI=$<TARGET_FILE:dsd-neo> -D
            DSD_NEO_CLI_SMOKE_MODE=invalid-option -P
            ${PROJECT_SOURCE_DIR}/tests/cmake/RunCliSmoke.cmake
    )

    add_test(
        NAME CLI_INVALID_SHORT_OPTION_SMOKE
        COMMAND
            ${CMAKE_COMMAND} -D DSD_NEO_CLI=$<TARGET_FILE:dsd-neo> -D
            DSD_NEO_CLI_SMOKE_MODE=invalid-short-option -P
            ${PROJECT_SOURCE_DIR}/tests/cmake/RunCliSmoke.cmake
    )

    add_test(
        NAME CLI_MISSING_ARGUMENT_SMOKE
        COMMAND
            ${CMAKE_COMMAND} -D DSD_NEO_CLI=$<TARGET_FILE:dsd-neo> -D
            DSD_NEO_CLI_SMOKE_MODE=missing-argument -P
            ${PROJECT_SOURCE_DIR}/tests/cmake/RunCliSmoke.cmake
    )

    # Each smoke test's temp folder (cmake/TestTmpdir.cmake).
    include(TestTmpdir)
    dsd_neo_add_test_tmpdirs()
endif()

## Fast-math now configured globally when enabled

## LTO/IPO now configured globally for Release when enabled

include(GNUInstallDirs)
install(TARGETS dsd-neo DESTINATION ${CMAKE_INSTALL_BINDIR})

# man page from executable help output
#
# help2man runs the freshly built binary, so it cannot work when cross
# compiling — the host cannot execute the target binary.
find_program(HELP2MAN_FOUND help2man)
if(CMAKE_CROSSCOMPILING)
    set(HELP2MAN_FOUND OFF)
endif()
if(HELP2MAN_FOUND)
    add_custom_command(
        TARGET dsd-neo
        POST_BUILD
        COMMAND help2man
        ARGS
            -n "Digital Speech Decoder" --version-string=${GIT_TAG} -o
            ${CMAKE_CURRENT_BINARY_DIR}/dsd-neo.1 --no-info
            $<TARGET_FILE:dsd-neo>
    )
    install(
        FILES ${CMAKE_CURRENT_BINARY_DIR}/dsd-neo.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
    )
endif()
