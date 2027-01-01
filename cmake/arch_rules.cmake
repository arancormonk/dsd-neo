#
# Architecture guardrails check (cross-platform, CMake-only).
#
# Usage:
#   cmake -P cmake/arch_rules.cmake
#

if(NOT DEFINED CMAKE_SCRIPT_MODE_FILE)
    message(FATAL_ERROR "ARCH_RULES: must be run via 'cmake -P <script>'")
endif()

get_filename_component(
    _ARCH_RULES_SCRIPT_DIR
    "${CMAKE_SCRIPT_MODE_FILE}"
    DIRECTORY
)
get_filename_component(
    _ARCH_RULES_ROOT_DIR
    "${_ARCH_RULES_SCRIPT_DIR}"
    DIRECTORY
)

set(_ARCH_RULES_GLOBS
    "${_ARCH_RULES_ROOT_DIR}/src/*.c"
    "${_ARCH_RULES_ROOT_DIR}/src/*.cc"
    "${_ARCH_RULES_ROOT_DIR}/src/*.cpp"
    "${_ARCH_RULES_ROOT_DIR}/src/*.cxx"
    "${_ARCH_RULES_ROOT_DIR}/src/*.h"
    "${_ARCH_RULES_ROOT_DIR}/src/*.hpp"
    "${_ARCH_RULES_ROOT_DIR}/include/dsd-neo/*.h"
    "${_ARCH_RULES_ROOT_DIR}/include/dsd-neo/*.hpp"
    "${_ARCH_RULES_ROOT_DIR}/android/*.c"
    "${_ARCH_RULES_ROOT_DIR}/android/*.cc"
    "${_ARCH_RULES_ROOT_DIR}/android/*.cpp"
    "${_ARCH_RULES_ROOT_DIR}/android/*.cxx"
    "${_ARCH_RULES_ROOT_DIR}/android/*.h"
    "${_ARCH_RULES_ROOT_DIR}/android/*.hpp"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.c"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.cc"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.cpp"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.cxx"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.h"
    "${_ARCH_RULES_ROOT_DIR}/apps/*.hpp"
)

file(
    GLOB_RECURSE _ARCH_RULES_FILES
    RELATIVE "${_ARCH_RULES_ROOT_DIR}"
    LIST_DIRECTORIES false
    ${_ARCH_RULES_GLOBS}
)

list(FILTER _ARCH_RULES_FILES EXCLUDE REGEX "^(src|android)/third_party/")
list(SORT _ARCH_RULES_FILES)

set(_ARCH_RULES_VIOLATIONS 0)

foreach(_ARCH_RULES_REL IN LISTS _ARCH_RULES_FILES)
    set(_ARCH_RULES_ABS "${_ARCH_RULES_ROOT_DIR}/${_ARCH_RULES_REL}")

    file(
        STRINGS "${_ARCH_RULES_ABS}"
        _ARCH_RULES_ALTERNATENAME_LINES
        REGEX
            "^[ \t]*#[ \t]*pragma[ \t]+comment[ \t]*\\([ \t]*linker[ \t]*,[ \t]*\"/alternatename:"
    )

    foreach(
        _ARCH_RULES_ALTERNATENAME_LINE
        IN
        LISTS _ARCH_RULES_ALTERNATENAME_LINES
    )
        string(
            STRIP "${_ARCH_RULES_ALTERNATENAME_LINE}"
            _ARCH_RULES_ALTERNATENAME_LINE_STRIPPED
        )
        message(
            SEND_ERROR
            "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden /alternatename pragma '${_ARCH_RULES_ALTERNATENAME_LINE_STRIPPED}'"
        )
        math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
    endforeach()

    if(_ARCH_RULES_REL MATCHES "^(src|android|apps)/")
        file(
            STRINGS "${_ARCH_RULES_ABS}"
            _ARCH_RULES_WEAK_LINES
            REGEX "__attribute__[ \t]*\\(\\(weak\\)\\)"
        )

        foreach(_ARCH_RULES_WEAK_LINE IN LISTS _ARCH_RULES_WEAK_LINES)
            if(_ARCH_RULES_WEAK_LINE MATCHES "^[ \t]*(//|/\\*)")
                continue()
            endif()

            string(
                STRIP "${_ARCH_RULES_WEAK_LINE}"
                _ARCH_RULES_WEAK_LINE_STRIPPED
            )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden weak symbol usage '${_ARCH_RULES_WEAK_LINE_STRIPPED}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
        endforeach()
    endif()

    set(_ARCH_RULES_UI_FORBIDDEN_AREA OFF)
    if(
        _ARCH_RULES_REL
            MATCHES
            "^(src/dsp/|src/protocol/|include/dsd-neo/dsp/|include/dsd-neo/protocol/)"
    )
        set(_ARCH_RULES_UI_FORBIDDEN_AREA ON)
    endif()

    set(_ARCH_RULES_IO_FORBIDDEN_AREA OFF)
    if(
        _ARCH_RULES_REL
            MATCHES
            "^(src/core/|src/dsp/|src/protocol/|include/dsd-neo/core/|include/dsd-neo/dsp/|include/dsd-neo/protocol/)"
    )
        set(_ARCH_RULES_IO_FORBIDDEN_AREA ON)
    endif()

    set(_ARCH_RULES_ENGINE_FORBIDDEN_AREA OFF)
    if(_ARCH_RULES_REL MATCHES "^(src/engine/|include/dsd-neo/engine/)")
        set(_ARCH_RULES_ENGINE_FORBIDDEN_AREA ON)
    endif()

    set(_ARCH_RULES_FRONTEND_KIND_BACKEND_AREA OFF)
    if(
        _ARCH_RULES_REL
            MATCHES
            "^(src/dsp/|src/protocol/|src/engine/|include/dsd-neo/dsp/|include/dsd-neo/protocol/|include/dsd-neo/engine/)"
    )
        set(_ARCH_RULES_FRONTEND_KIND_BACKEND_AREA ON)
    endif()

    set(_ARCH_RULES_BACKEND_FRONTEND_FORBIDDEN_AREA OFF)
    if(
        _ARCH_RULES_REL
            MATCHES
            "^(src/core/|src/runtime/|src/dsp/|src/io/|src/protocol/|src/engine/|include/dsd-neo/core/|include/dsd-neo/runtime/|include/dsd-neo/dsp/|include/dsd-neo/io/|include/dsd-neo/protocol/|include/dsd-neo/engine/)"
    )
        set(_ARCH_RULES_BACKEND_FRONTEND_FORBIDDEN_AREA ON)
    endif()

    # The programs that host the engine: the command-line program and the Android
    # shell. They parse options and own dsd_opts/dsd_state, so they start the
    # engine and pick a receiver, which src/ui/ may not.
    set(_ARCH_RULES_HOST_AREA OFF)
    if(_ARCH_RULES_REL MATCHES "^(android|apps)/")
        set(_ARCH_RULES_HOST_AREA ON)
    endif()

    set(_ARCH_RULES_UI_RTL_FORBIDDEN_AREA OFF)
    if(_ARCH_RULES_REL MATCHES "^src/ui/")
        set(_ARCH_RULES_UI_RTL_FORBIDDEN_AREA ON)
    endif()

    # No frontend, host programs included, calls the radio stream itself.
    set(_ARCH_RULES_RTL_STREAM_FORBIDDEN_AREA OFF)
    if(_ARCH_RULES_UI_RTL_FORBIDDEN_AREA OR _ARCH_RULES_HOST_AREA)
        set(_ARCH_RULES_RTL_STREAM_FORBIDDEN_AREA ON)
    endif()

    # The Android sources no host test compiles, which alone may use JNI and the
    # NDK; the rest of android/ is built and tested on the host.
    set(_ARCH_RULES_JNI_AREA OFF)
    if(
        _ARCH_RULES_REL
            MATCHES
            "^android/(decoder_host_android|dsdneo_jni|main)\\.cpp$"
    )
        set(_ARCH_RULES_JNI_AREA ON)
    endif()

    # The two window programs' sources, but for those documented free of Qt, which run the engine or serve it.
    set(_ARCH_RULES_QT_AREA OFF)
    if(
        _ARCH_RULES_REL MATCHES "^src/ui/qt/"
        OR (
            _ARCH_RULES_REL MATCHES "^android/"
            AND NOT _ARCH_RULES_REL
                MATCHES
                "^android/(run_status|session_objects|session_state_map|start_argv|start_status|teardown_receiver)\\.(h|cpp)$"
        )
        OR (
            _ARCH_RULES_REL MATCHES "^apps/dsd-gui/"
            AND NOT _ARCH_RULES_REL
                MATCHES
                "^apps/dsd-gui/(console_capture|engine_run)\\.(h|cpp)$"
        )
    )
        set(_ARCH_RULES_QT_AREA ON)
    endif()

    set(_ARCH_RULES_PUBLIC_FRONTEND_AREA OFF)
    if(_ARCH_RULES_REL MATCHES "^include/dsd-neo/app_control/")
        set(_ARCH_RULES_PUBLIC_FRONTEND_AREA ON)
    endif()

    file(
        STRINGS "${_ARCH_RULES_ABS}"
        _ARCH_RULES_EXIT_LINES
        REGEX "(^|[^A-Za-z0-9_])exit[ \t]*\\("
    )

    foreach(_ARCH_RULES_EXIT_LINE IN LISTS _ARCH_RULES_EXIT_LINES)
        if(_ARCH_RULES_EXIT_LINE MATCHES "^[ \t]*(//|/\\*)")
            continue()
        endif()

        if(_ARCH_RULES_EXIT_LINE MATCHES "\"[^\"]*exit[ \t]*\\(")
            continue()
        endif()

        # A comment's later line: exit() returns nothing, so no code line can
        # start by multiplying with it.
        if(_ARCH_RULES_EXIT_LINE MATCHES "^[ \t]*\\*[ \t]")
            continue()
        endif()

        # Leaving Qt's event loop does not end the process.
        if(_ARCH_RULES_REL MATCHES "^(android|apps/dsd-gui)/")
            string(
                REGEX REPLACE "Q(Core|Gui)?Application::exit[ \t]*\\("
                ""
                _ARCH_RULES_EXIT_REST
                "${_ARCH_RULES_EXIT_LINE}"
            )
            if(
                NOT _ARCH_RULES_EXIT_REST MATCHES "(^|[^A-Za-z0-9_])exit[ \t]*\\("
            )
                continue()
            endif()
        endif()

        string(STRIP "${_ARCH_RULES_EXIT_LINE}" _ARCH_RULES_EXIT_LINE_STRIPPED)
        message(
            SEND_ERROR
            "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden exit() usage '${_ARCH_RULES_EXIT_LINE_STRIPPED}'"
        )
        math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
    endforeach()

    # A program decides once which lists it works on, in its main(): who else asks for a start of the library would
    # share, or make one, behind its back.
    if(
        _ARCH_RULES_REL MATCHES "^(src|android)/"
        AND NOT _ARCH_RULES_REL
            MATCHES
            "^src/(app_control/library/|ui/qt/first_library\\.cpp$)"
    )
        file(
            STRINGS "${_ARCH_RULES_ABS}"
            _ARCH_RULES_START_LINES
            REGEX
                "(^|[^A-Za-z0-9_])(dsd_app_library_start(_terminal)?|dsd_library::start)[ \t]*\\("
        )

        foreach(_ARCH_RULES_START_LINE IN LISTS _ARCH_RULES_START_LINES)
            if(_ARCH_RULES_START_LINE MATCHES "^[ \t]*(//|/\\*|\\*[ \t])")
                continue()
            endif()

            string(
                STRIP "${_ARCH_RULES_START_LINE}"
                _ARCH_RULES_START_LINE_STRIPPED
            )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: only the programs start the library '${_ARCH_RULES_START_LINE_STRIPPED}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
        endforeach()
    endif()

    if(_ARCH_RULES_FRONTEND_KIND_BACKEND_AREA)
        file(
            STRINGS "${_ARCH_RULES_ABS}"
            _ARCH_RULES_FRONTEND_KIND_LINES
            REGEX "((->)|(\\.))frontend_kind"
        )

        foreach(
            _ARCH_RULES_FRONTEND_KIND_LINE
            IN
            LISTS _ARCH_RULES_FRONTEND_KIND_LINES
        )
            if(_ARCH_RULES_FRONTEND_KIND_LINE MATCHES "^[ \t]*(//|/\\*)")
                continue()
            endif()

            string(
                STRIP "${_ARCH_RULES_FRONTEND_KIND_LINE}"
                _ARCH_RULES_FRONTEND_KIND_LINE_STRIPPED
            )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: backend code must use frontend predicates, not direct frontend_kind access '${_ARCH_RULES_FRONTEND_KIND_LINE_STRIPPED}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
        endforeach()
    endif()

    if(_ARCH_RULES_RTL_STREAM_FORBIDDEN_AREA)
        file(
            STRINGS "${_ARCH_RULES_ABS}"
            _ARCH_RULES_UI_RTL_CALL_LINES
            REGEX "rtl_stream_"
        )

        foreach(
            _ARCH_RULES_UI_RTL_CALL_LINE
            IN
            LISTS _ARCH_RULES_UI_RTL_CALL_LINES
        )
            if(_ARCH_RULES_UI_RTL_CALL_LINE MATCHES "^[ \t]*(//|/\\*)")
                continue()
            endif()

            string(
                STRIP "${_ARCH_RULES_UI_RTL_CALL_LINE}"
                _ARCH_RULES_UI_RTL_CALL_LINE_STRIPPED
            )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: frontends must use app-control metrics, not rtl_stream_* directly '${_ARCH_RULES_UI_RTL_CALL_LINE_STRIPPED}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
        endforeach()
    endif()

    if(_ARCH_RULES_PUBLIC_FRONTEND_AREA)
        file(
            STRINGS "${_ARCH_RULES_ABS}"
            _ARCH_RULES_CURSES_TOKEN_LINES
            REGEX
                "(^|[^A-Za-z0-9_])(WINDOW|stdscr|getch|printw)([^A-Za-z0-9_]|$)"
        )

        foreach(
            _ARCH_RULES_CURSES_TOKEN_LINE
            IN
            LISTS _ARCH_RULES_CURSES_TOKEN_LINES
        )
            if(_ARCH_RULES_CURSES_TOKEN_LINE MATCHES "^[ \t]*(//|/\\*)")
                continue()
            endif()

            string(
                STRIP "${_ARCH_RULES_CURSES_TOKEN_LINE}"
                _ARCH_RULES_CURSES_TOKEN_LINE_STRIPPED
            )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: frontend boundary must not reference terminal/curses symbol '${_ARCH_RULES_CURSES_TOKEN_LINE_STRIPPED}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
        endforeach()
    endif()

    file(
        STRINGS "${_ARCH_RULES_ABS}"
        _ARCH_RULES_INCLUDE_LINES
        REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"][^>\"]+[>\"]"
    )

    if(NOT _ARCH_RULES_INCLUDE_LINES)
        continue()
    endif()

    foreach(_ARCH_RULES_LINE IN LISTS _ARCH_RULES_INCLUDE_LINES)
        string(
            REGEX REPLACE
                "^[ \t]*#[ \t]*include[ \t]*[<\"]([^>\"]+)[>\"][ \t]*.*"
            "\\1"
            _ARCH_RULES_HEADER
            "${_ARCH_RULES_LINE}"
        )

        # audio_error_internal.h defines the audio backends' last-error store with
        # internal linkage, so an including translation unit gets its own private copy
        # rather than a link error. src/platform/CMakeLists.txt compiles exactly one of
        # the audio backends below, which is what makes that one copy process-wide;
        # any other includer would be a second, silently divergent store whose
        # set_error() dsd_audio_get_error() could never report.
        if(_ARCH_RULES_HEADER MATCHES "(^|/)audio_error_internal\\.h$")
            if(
                NOT _ARCH_RULES_REL
                    MATCHES
                    "^src/platform/audio_(pulse|portaudio|aaudio|null)\\.c$"
            )
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: audio_error_internal.h defines a static store and may only be included by a mutually exclusive audio backend under src/platform/"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
            endif()
            continue()
        endif()

        if(_ARCH_RULES_PUBLIC_FRONTEND_AREA)
            if(
                _ARCH_RULES_HEADER MATCHES "^dsd-neo/core/(opts|state)\\.h$"
                OR _ARCH_RULES_HEADER MATCHES "^dsd-neo/io/"
                OR _ARCH_RULES_HEADER MATCHES "^dsd-neo/protocol/"
                OR _ARCH_RULES_HEADER
                    MATCHES
                    "^dsd-neo/ui/(terminal|ncurses|menu_)"
                OR _ARCH_RULES_HEADER STREQUAL "dsd-neo/platform/curses_compat.h"
                OR _ARCH_RULES_HEADER MATCHES "(^|.*/)(curses|ncurses)\\.h$"
                OR _ARCH_RULES_HEADER
                    MATCHES
                    "(^|.*/)(dsd_ncurses_|ncurses_|menu_)[^/]*\\.h$"
                OR _ARCH_RULES_HEADER MATCHES "^Qt[A-Za-z0-9]*(/|$)"
                OR _ARCH_RULES_HEADER MATCHES "^Q[A-Z][A-Za-z0-9_]*$"
                OR _ARCH_RULES_HEADER MATCHES "^q[a-z0-9_]+[.]h$"
            )
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: public frontend headers must use app-control boundary, not '${_ARCH_RULES_HEADER}'"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
                continue()
            endif()
        endif()

        if(
            _ARCH_RULES_BACKEND_FRONTEND_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/ui/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: backend code must not include UI header '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_BACKEND_FRONTEND_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/app_control/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: backend code must not include app-control header '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_UI_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/ui/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden UI include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_ENGINE_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/ui/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden UI include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_ENGINE_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/app_control/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden app-control include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            (
                _ARCH_RULES_UI_FORBIDDEN_AREA
                OR _ARCH_RULES_REL MATCHES "^src/ui/qt/"
            )
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/engine/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden engine include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        # The engine's host API and the receiver's device policy are what a program
        # that runs the engine needs; signal processing, decoding and the radio
        # stream reach it through app-control and the runtime.
        if(
            _ARCH_RULES_HOST_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/(dsp|engine|fec|io|protocol)/"
            AND NOT _ARCH_RULES_HEADER
                MATCHES
                "^dsd-neo/(engine/engine|io/rtl_device|io/rtl_device_select)\\.h$"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: a host program must use app-control or the runtime, not backend header '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_REL MATCHES "^(android|apps/dsd-gui)/"
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/ui/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: the window programs must not include terminal UI header '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            (
                _ARCH_RULES_REL MATCHES "^src/ui/qt/"
                OR (_ARCH_RULES_HOST_AREA AND NOT _ARCH_RULES_JNI_AREA)
            )
            AND _ARCH_RULES_HEADER
                MATCHES
                "^(jni[.]h$|android/|(Qt[A-Za-z]*/)?(Qt?Jni[A-Za-z]*$|qjni[a-z_]*[.]h$|qcoreapplication_platform[.]h$))"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden platform include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_IO_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/io/"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden IO include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(
            _ARCH_RULES_UI_RTL_FORBIDDEN_AREA
            AND _ARCH_RULES_HEADER MATCHES "^dsd-neo/io/rtl"
        )
            message(
                SEND_ERROR
                "ARCH_RULES: ${_ARCH_RULES_REL}: terminal UI must use app-control metrics, not RTL include '${_ARCH_RULES_HEADER}'"
            )
            math(EXPR _ARCH_RULES_VIOLATIONS "${_ARCH_RULES_VIOLATIONS} + 1")
            continue()
        endif()

        if(_ARCH_RULES_HEADER STREQUAL "dsd-neo/platform/curses_compat.h")
            if(NOT _ARCH_RULES_REL MATCHES "^src/ui/terminal/")
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden curses wrapper include '${_ARCH_RULES_HEADER}'"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
            endif()
            continue()
        endif()

        # libusb is called directly only to identify and reset the running RTL-SDR;
        # everything else reaches USB through librtlsdr or the SDR libraries.
        if(_ARCH_RULES_HEADER MATCHES "(^|.*/)libusb\\.h$")
            if(NOT _ARCH_RULES_REL STREQUAL "src/io/radio/rtl_usb_identity.cpp")
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden libusb include '${_ARCH_RULES_HEADER}' (libusb is confined to src/io/radio/rtl_usb_identity.cpp)"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
            endif()
            continue()
        endif()

        if(
            NOT _ARCH_RULES_HEADER MATCHES "^dsd-neo/"
            AND _ARCH_RULES_HEADER MATCHES "(^|.*/)(curses|ncurses)\\.h$"
        )
            if(
                NOT (
                    _ARCH_RULES_REL
                        STREQUAL
                        "include/dsd-neo/platform/curses_compat.h"
                    OR _ARCH_RULES_REL MATCHES "^src/ui/terminal/"
                )
            )
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden curses include '${_ARCH_RULES_HEADER}'"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
            endif()
            continue()
        endif()

        if(
            _ARCH_RULES_HEADER MATCHES "^Qt[A-Za-z0-9]*(/|$)"
            OR _ARCH_RULES_HEADER MATCHES "^Q[A-Z][A-Za-z0-9_]*$"
            OR _ARCH_RULES_HEADER MATCHES "^q[a-z0-9_]+[.]h$"
        )
            if(NOT _ARCH_RULES_QT_AREA)
                message(
                    SEND_ERROR
                    "ARCH_RULES: ${_ARCH_RULES_REL}: forbidden Qt include '${_ARCH_RULES_HEADER}' (Qt is confined to src/ui/qt/, apps/dsd-gui/ and the Android shell's Qt sources)"
                )
                math(
                    EXPR _ARCH_RULES_VIOLATIONS
                    "${_ARCH_RULES_VIOLATIONS} + 1"
                )
            endif()
            continue()
        endif()
    endforeach()
endforeach()

if(_ARCH_RULES_VIOLATIONS GREATER 0)
    message(
        FATAL_ERROR
        "ARCH_RULES: ${_ARCH_RULES_VIOLATIONS} violation(s) found"
    )
endif()

message(STATUS "ARCH_RULES: OK")
