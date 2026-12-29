cmake_minimum_required(VERSION 3.20)
project(dsd-neo VERSION 2.14.1 LANGUAGES C CXX)
if(POLICY CMP0083)
    cmake_policy(SET CMP0083 NEW)
endif()
# Drop repeated libraries from link lines where the linker resolves them without
# repeats (Apple ld, MSVC link); Apple ld warns about every duplicate otherwise.
# GNU-style linkers keep the repeats that circular static dependencies need.
if(POLICY CMP0156)
    cmake_policy(SET CMP0156 NEW)
endif()
include(CTest) # provides BUILD_TESTING and enables tests when on
enable_testing()
include(GNUInstallDirs)

# dsd-neo's own libraries are internal and always static: they call into each
# other in cycles, the tests replace some of their functions at link time, and
# only the programs are installed. Some distribution macros pass
# BUILD_SHARED_LIBS=ON to every build; inside this project it stays off, so no
# library the project adds, with or without a type, becomes a shared one.
if(DEFINED CACHE{BUILD_SHARED_LIBS} AND "$CACHE{BUILD_SHARED_LIBS}")
    message(
        STATUS
        "BUILD_SHARED_LIBS=ON is ignored: dsd-neo's own libraries are always static"
    )
endif()
set(BUILD_SHARED_LIBS OFF)

# Prefer modern list operations to update module path
list(PREPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# Platform detection and configuration
include(Platform)
# Curses/PDCurses selection - set early before find_package
if(NOT WIN32)
    # Prefer ncurses wide-character support on POSIX.
    set(CURSES_NEED_NCURSES TRUE)
    set(CURSES_NEED_WIDE TRUE)
endif()

# Language and build defaults
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# 64-bit file offsets on every POSIX build. Without them a 32-bit glibc build
# fails with EOVERFLOW: stat() and fstat() for a file over 2 GiB or a 64-bit inode
# number (a FIFO on overlayfs, a file on XFS or NFS), readdir() for an entry with
# such an inode, and seeks past 2 GiB; a 32-bit bionic build cannot seek past 2 GiB. Set at directory scope before the
# first subdirectory, so every target takes it, vendored code included, and on the
# command line, ahead of the forced safe_api.h include and every system header.
# Where off_t is already 64-bit it changes no type's width. Windows is left out:
# MSVC ignores it, mingw-w64 would remap off_t and lseek, and its dsd_stat_t is
# struct _stat64. include/dsd-neo/platform/file_compat.h asserts the widths, so a
# file that includes it and would get a narrow layout fails to compile.
if(NOT WIN32)
    add_compile_definitions(_FILE_OFFSET_BITS=64)
endif()

# MSVC: enable C11 atomics for <stdatomic.h>
#
# MSVC currently requires explicit opt-in for C11 atomics; otherwise it defines
# __STDC_NO_ATOMICS__ and <stdatomic.h> hard-errors (vcruntime_c11_stdatomic.h).
if(MSVC)
    # Visual Studio generators are more reliable when these are applied via the
    # language-specific C flags rather than directory compile options.
    if(NOT CMAKE_C_FLAGS MATCHES "/experimental:c11atomics")
        string(
            APPEND CMAKE_C_FLAGS
            " /std:c11 /Zc:__STDC__ /experimental:c11atomics"
        )
    endif()
    # MSVC does not define common math constants (e.g., M_PI) unless explicitly enabled.
    add_compile_definitions(_USE_MATH_DEFINES)
endif()

# Modern build options (aligned with mbelib-neo style)
option(DSD_ENABLE_WARNINGS "Enable common warning flags" ON)
option(DSD_WARNINGS_AS_ERRORS "Treat warnings as errors" ON)
option(
    DSD_ENABLE_FAST_MATH
    "Enable fast-math optimizations (may relax IEEE semantics)"
    OFF
)
option(
    DSD_ENABLE_LTO
    "Enable Link Time Optimization (IPO/LTO) for Release builds"
    OFF
)
option(
    DSD_ENABLE_HARDENING
    "Enable Release-like compiler and linker hardening when supported"
    ON
)
option(
    DSD_ENABLE_NATIVE
    "Tune Release-like builds for the build host CPU when safe (OFF for portable binaries)"
    ON
)
option(DSD_ENABLE_ASAN "Enable AddressSanitizer in Debug builds" OFF)
option(DSD_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer in Debug builds" OFF)
option(DSD_ENABLE_TSAN "Enable ThreadSanitizer in Debug builds" OFF)
option(
    DSD_ENABLE_FUZZING
    "Enable libFuzzer instrumentation and fuzz targets"
    OFF
)
option(DSD_ENABLE_RTLSDR "Enable RTL-SDR backend support" ON)
option(DSD_ENABLE_AIRSPY "Enable native Airspy R2/Mini support" ON)
option(
    DSD_REQUIRE_AIRSPY
    "Fail configure unless native Airspy support is available"
    OFF
)
option(DSD_ENABLE_SOAPYSDR "Enable SoapySDR backend support" ON)
option(DSD_ENABLE_TERMINAL_UI "Enable ncurses/PDCurses terminal frontend" ON)
include(cmake/QtUi.cmake) # DSD_ENABLE_QT_UI
# The third-party TCP JSON control/telemetry API is desktop-only; Android does
# not build or link it.
option(
    DSD_ENABLE_API
    "Enable the third-party TCP JSON control/telemetry API"
    ON
)
if(ANDROID)
    set(DSD_ENABLE_API OFF CACHE BOOL "" FORCE)
endif()
set(DSD_SOAPYSDR_MIN_VERSION "0.8.1")
option(
    DSD_REQUIRE_RTLSDR
    "Fail configure when RTL-SDR is enabled but not found"
    OFF
)
option(
    DSD_REQUIRE_SOAPYSDR
    "Fail configure when SoapySDR is enabled but not found"
    OFF
)
# Codec2, libcurl and expat are auto-detected, and a build that silently loses
# one still links: M17 just stops emitting voice, rdio uploads disappear, and
# RadioReference import goes unavailable. Cross builds cannot be smoke-tested on
# the build host, so let them demand the dependency instead of degrading
# quietly. Use CMAKE_DISABLE_FIND_PACKAGE_CODEC2/CURL/EXPAT to turn detection
# off outright.
option(DSD_REQUIRE_CODEC2 "Fail configure when Codec2 is not found" OFF)
option(DSD_REQUIRE_CURL "Fail configure when libcurl is not found" OFF)
option(DSD_REQUIRE_EXPAT "Fail configure when expat is not found" OFF)
# For a package that takes its libcurl to other systems. From 7.70 on libcurl says itself where it looks.
set(DSD_CURL_CA_BUNDLE
    ""
    CACHE STRING
    "The CA bundle compiled into a libcurl older than 7.70 (empty: not known)"
)

# RadioReference issues an application key per application. Bake it in when one
# is supplied, otherwise the app prompts the user for their own. Prefer the
# environment variable: -D writes the value into CMakeCache.txt in plaintext,
# while the env-var route keeps it out of the build tree entirely.
set(DSD_RR_APP_KEY
    ""
    CACHE STRING
    "RadioReference application key baked into this build"
)
if(DSD_RR_APP_KEY STREQUAL "" AND DEFINED ENV{DSD_RR_APP_KEY})
    set(DSD_RR_APP_KEY "$ENV{DSD_RR_APP_KEY}")
endif()
# Load-bearing: configure_file substitutes verbatim into a C string literal with
# no escaping, so a quote or backslash here would emit a file that cannot
# compile. Never echo the value in the message.
if(
    NOT DSD_RR_APP_KEY STREQUAL ""
    AND NOT DSD_RR_APP_KEY MATCHES "^[A-Za-z0-9._~-]+$"
)
    message(
        FATAL_ERROR
        "DSD_RR_APP_KEY must match ^[A-Za-z0-9._~-]+$ (it is substituted verbatim into a C string literal)."
    )
endif()
# dsd_rr_auth::app_key holds 63 characters and a NUL; a longer key would fail every request at run time.
string(LENGTH "${DSD_RR_APP_KEY}" _dsd_rr_app_key_length)
if(_dsd_rr_app_key_length GREATER 63)
    message(FATAL_ERROR "DSD_RR_APP_KEY must be at most 63 characters.")
endif()
option(
    DSD_FORCE_RADIO_PIPELINE
    "Build the radio pipeline (rtl_tcp, radio-path IQ replay) without an SDR library"
    OFF
)
option(
    DSD_ANDROID_VENDORED_RTLSDR
    "Build the vendored libusb + librtlsdr under android/third_party instead of searching for them"
    OFF
)
if(DSD_ANDROID_VENDORED_RTLSDR AND NOT ANDROID)
    message(
        FATAL_ERROR
        "DSD_ANDROID_VENDORED_RTLSDR=ON is Android-only; the vendored tree targets Bionic and usbfs via a wrapped descriptor."
    )
endif()

# -----------------------------------------------------------------------------
# Common warning flags (target-scoped)
#
# This project keeps warnings target-scoped (not global add_compile_options) so
# third-party code and unrelated targets aren't affected. Targets should link
# this helper target PRIVATE.
# -----------------------------------------------------------------------------

add_library(dsd-neo_safe_api INTERFACE)
target_include_directories(
    dsd-neo_safe_api
    INTERFACE ${PROJECT_SOURCE_DIR}/include
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    target_compile_definitions(dsd-neo_safe_api INTERFACE _GNU_SOURCE)
endif()
if(MSVC)
    target_compile_options(
        dsd-neo_safe_api
        INTERFACE
            $<$<COMPILE_LANGUAGE:C>:/FI${PROJECT_SOURCE_DIR}/include/dsd-neo/core/safe_api.h>
            $<$<COMPILE_LANGUAGE:CXX>:/FI${PROJECT_SOURCE_DIR}/include/dsd-neo/core/safe_api.h>
    )
else()
    target_compile_options(
        dsd-neo_safe_api
        INTERFACE
            $<$<COMPILE_LANGUAGE:C>:-include>
            $<$<COMPILE_LANGUAGE:C>:dsd-neo/core/safe_api.h>
            $<$<COMPILE_LANGUAGE:CXX>:-include>
            $<$<COMPILE_LANGUAGE:CXX>:dsd-neo/core/safe_api.h>
    )
endif()

# The sanitizer, hardening and warning options sit in three option-only targets that link nothing else, so
# dsd-neo_console_line (below), which dsd-neo_safe_api links into every target, can build with them without a cycle.
# dsd-neo_sanitizers, dsd-neo_hardening and dsd-neo_warnings, defined after them, add the safe API as before.
add_library(dsd-neo_sanitizer_options INTERFACE)

if(DSD_ENABLE_TSAN AND (DSD_ENABLE_ASAN OR DSD_ENABLE_UBSAN))
    message(
        FATAL_ERROR
        "DSD_ENABLE_TSAN must use a separate build from ASan/UBSan."
    )
endif()

if(DSD_ENABLE_FUZZING AND DSD_ENABLE_TSAN)
    message(
        FATAL_ERROR
        "DSD_ENABLE_FUZZING must not be combined with ThreadSanitizer."
    )
endif()

if(
    (DSD_ENABLE_ASAN OR DSD_ENABLE_UBSAN OR DSD_ENABLE_TSAN)
    AND (
        NOT CMAKE_C_COMPILER_ID MATCHES "Clang|GNU"
        OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"
    )
)
    message(FATAL_ERROR "DSD sanitizer builds require Clang or GCC.")
endif()

if(
    DSD_ENABLE_FUZZING
    AND (
        NOT CMAKE_C_COMPILER_ID MATCHES "Clang"
        OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang"
    )
)
    message(FATAL_ERROR "DSD_ENABLE_FUZZING requires Clang libFuzzer support.")
endif()

if(DSD_ENABLE_TSAN AND WIN32)
    message(
        FATAL_ERROR
        "DSD_ENABLE_TSAN is supported only on POSIX Clang/GCC builds."
    )
endif()

if(CMAKE_BUILD_TYPE MATCHES "Debug")
    set(_dsd_san_cflags "")
    set(_dsd_san_ldflags "")

    if(DSD_ENABLE_ASAN)
        list(APPEND _dsd_san_cflags -fsanitize=address -fno-omit-frame-pointer)
        list(APPEND _dsd_san_ldflags -fsanitize=address)
    endif()

    if(DSD_ENABLE_UBSAN)
        list(APPEND _dsd_san_cflags -fsanitize=undefined)
        list(APPEND _dsd_san_ldflags -fsanitize=undefined)
    endif()

    if(DSD_ENABLE_TSAN)
        list(APPEND _dsd_san_cflags -fsanitize=thread -fno-omit-frame-pointer)
        list(APPEND _dsd_san_ldflags -fsanitize=thread)
        # GCC's -Wtsan reports that ThreadSanitizer cannot model atomic_thread_fence.
        # That is a statement about the sanitizer's coverage, not a defect: the wideband
        # spectrum publisher (src/io/radio/rtl_wideband_spectrum.cpp) is a seqlock, and a
        # seqlock needs standalone release/acquire fences to order its payload against the
        # sequence counter. GCC raises the diagnostic from inside libstdc++'s <atomic>,
        # where no pragma at our call site reaches it, so with -Werror it makes the whole
        # preset unbuildable. CI runs this preset under clang, which has no such warning,
        # which is why it only bites locally.
        #
        # Per-language, not per-configuration: the diagnostic comes out of libstdc++, so
        # it is C++-only, and testing both compiler ids meant a mixed CC=clang CXX=g++
        # tree withheld the flag from the very TU that needs it and stayed unbuildable.
        # The genex also keeps clang from ever seeing -Wno-tsan, which it rejects as an
        # unknown warning option under -Werror.
        list(
            APPEND _dsd_san_cflags
            $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU>>:-Wno-tsan>
        )
    endif()

    if(_dsd_san_cflags)
        target_compile_options(
            dsd-neo_sanitizer_options
            INTERFACE ${_dsd_san_cflags}
        )
    endif()
    if(_dsd_san_ldflags)
        target_link_options(
            dsd-neo_sanitizer_options
            INTERFACE ${_dsd_san_ldflags}
        )
    endif()
    if(DSD_ENABLE_FUZZING)
        target_compile_options(
            dsd-neo_sanitizer_options
            INTERFACE
                $<$<COMPILE_LANGUAGE:C>:-fsanitize=fuzzer-no-link>
                $<$<COMPILE_LANGUAGE:CXX>:-fsanitize=fuzzer-no-link>
        )
    endif()
elseif(
    DSD_ENABLE_ASAN
    OR DSD_ENABLE_UBSAN
    OR DSD_ENABLE_TSAN
    OR DSD_ENABLE_FUZZING
)
    message(
        WARNING
        "DSD sanitizer/fuzzing options are enabled only for Debug builds."
    )
endif()

add_library(dsd-neo_hardening_options INTERFACE)
target_link_libraries(
    dsd-neo_hardening_options
    INTERFACE dsd-neo_sanitizer_options
)

function(_dsd_flags_define_fortify out_var lang)
    set(_dsd_fortify_defined OFF)
    foreach(
        _dsd_flag_var
        IN
        ITEMS
            CMAKE_${lang}_FLAGS
            CMAKE_${lang}_FLAGS_RELEASE
            CMAKE_${lang}_FLAGS_RELWITHDEBINFO
            CMAKE_${lang}_FLAGS_MINSIZEREL
    )
        if(
            DEFINED ${_dsd_flag_var}
            AND "${${_dsd_flag_var}}" MATCHES "_FORTIFY_SOURCE"
        )
            set(_dsd_fortify_defined ON)
            break()
        endif()
    endforeach()
    set(${out_var} "${_dsd_fortify_defined}" PARENT_SCOPE)
endfunction()

set(_dsd_release_like_config
    "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>"
)
set(_dsd_not_static_library
    "$<NOT:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,STATIC_LIBRARY>>"
)
set(_dsd_not_object_library
    "$<NOT:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,OBJECT_LIBRARY>>"
)
set(_dsd_linkable_target
    "$<AND:${_dsd_not_static_library},${_dsd_not_object_library}>"
)

if(DSD_ENABLE_HARDENING)
    if(
        CMAKE_C_COMPILER_ID MATCHES "Clang|GNU"
        AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"
    )
        _dsd_flags_define_fortify(_dsd_c_flags_define_fortify C)
        if(NOT _dsd_c_flags_define_fortify)
            target_compile_definitions(
                dsd-neo_hardening_options
                INTERFACE
                    "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:C>>:_FORTIFY_SOURCE=2>"
            )
        endif()
        _dsd_flags_define_fortify(_dsd_cxx_flags_define_fortify CXX)
        if(NOT _dsd_cxx_flags_define_fortify)
            target_compile_definitions(
                dsd-neo_hardening_options
                INTERFACE
                    "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:CXX>>:_FORTIFY_SOURCE=2>"
            )
        endif()

        include(CheckCCompilerFlag)
        include(CheckCXXCompilerFlag)
        check_c_compiler_flag(
            "-fstack-protector-strong"
            DSD_C_HAS_STACK_PROTECTOR_STRONG
        )
        check_cxx_compiler_flag(
            "-fstack-protector-strong"
            DSD_CXX_HAS_STACK_PROTECTOR_STRONG
        )
        if(DSD_C_HAS_STACK_PROTECTOR_STRONG)
            target_compile_options(
                dsd-neo_hardening_options
                INTERFACE
                    "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:C>>:-fstack-protector-strong>"
            )
        endif()
        if(DSD_CXX_HAS_STACK_PROTECTOR_STRONG)
            target_compile_options(
                dsd-neo_hardening_options
                INTERFACE
                    "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:CXX>>:-fstack-protector-strong>"
            )
        endif()

        if(NOT APPLE)
            check_c_compiler_flag(
                "-fstack-clash-protection"
                DSD_C_HAS_STACK_CLASH_PROTECTION
            )
            check_cxx_compiler_flag(
                "-fstack-clash-protection"
                DSD_CXX_HAS_STACK_CLASH_PROTECTION
            )
            if(DSD_C_HAS_STACK_CLASH_PROTECTION)
                target_compile_options(
                    dsd-neo_hardening_options
                    INTERFACE
                        "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:C>>:-fstack-clash-protection>"
                )
            endif()
            if(DSD_CXX_HAS_STACK_CLASH_PROTECTION)
                target_compile_options(
                    dsd-neo_hardening_options
                    INTERFACE
                        "$<$<AND:${_dsd_release_like_config},$<COMPILE_LANGUAGE:CXX>>:-fstack-clash-protection>"
                )
            endif()
        endif()

        if(UNIX AND NOT APPLE)
            include(CheckLinkerFlag)
            check_linker_flag(C "-Wl,-z,relro" DSD_LD_HAS_RELRO)
            check_linker_flag(C "-Wl,-z,now" DSD_LD_HAS_NOW)
            check_linker_flag(C "-pie" DSD_LD_HAS_PIE)
            if(DSD_LD_HAS_RELRO)
                target_link_options(
                    dsd-neo_hardening_options
                    INTERFACE "$<${_dsd_release_like_config}:-Wl,-z,relro>"
                )
            endif()
            if(DSD_LD_HAS_NOW)
                target_link_options(
                    dsd-neo_hardening_options
                    INTERFACE "$<${_dsd_release_like_config}:-Wl,-z,now>"
                )
            endif()
            if(DSD_LD_HAS_PIE)
                target_link_options(
                    dsd-neo_hardening_options
                    INTERFACE
                        "$<$<AND:${_dsd_release_like_config},$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>>:-pie>"
                )
            endif()
        endif()
    elseif(MSVC)
        target_link_options(
            dsd-neo_hardening_options
            INTERFACE
                "$<$<AND:${_dsd_release_like_config},${_dsd_linkable_target}>:/DYNAMICBASE>"
                "$<$<AND:${_dsd_release_like_config},${_dsd_linkable_target}>:/NXCOMPAT>"
        )
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            target_link_options(
                dsd-neo_hardening_options
                INTERFACE
                    "$<$<AND:${_dsd_release_like_config},${_dsd_linkable_target}>:/HIGHENTROPYVA>"
            )
        endif()
    endif()
endif()

add_library(dsd-neo_warning_options INTERFACE)
target_link_libraries(
    dsd-neo_warning_options
    INTERFACE dsd-neo_hardening_options
)

if(DSD_ENABLE_WARNINGS)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(
            dsd-neo_warning_options
            INTERFACE -Wall -Wextra -Wpedantic
        )
        target_compile_options(
            dsd-neo_warning_options
            INTERFACE
                -Wunused-but-set-variable
                -Wunused-variable
                -Wunused-parameter
                -Wempty-body
                -Wunused-label
                -Wformat=2
                -Wvla
                $<$<COMPILE_LANGUAGE:C>:-Wpointer-sign>
                $<$<COMPILE_LANGUAGE:C>:-Wstrict-prototypes>
                $<$<COMPILE_LANGUAGE:C>:-Wmissing-prototypes>
                $<$<COMPILE_LANGUAGE:C>:-Wold-style-definition>
                -Wmisleading-indentation
                -Wparentheses
                -Wunused-value
                -Wreturn-type
                -Wtautological-compare
        )
    elseif(MSVC)
        target_compile_options(
            dsd-neo_warning_options
            INTERFACE
                /W4
                # Match the GCC/Clang warning set (these are off unless explicitly enabled).
                /wd4244 # conversion, possible loss of data
                /wd4245 # signed/unsigned mismatch in assignment
                /wd4267 # conversion from 'size_t', possible loss of data
                /wd4389 # signed/unsigned mismatch
                /wd4456 # declaration hides previous local declaration
                /wd4459 # declaration hides global declaration
                /wd4127 # conditional expression is constant
        )
        # MSVC 19.44 (VS 2022 17.14) reports C5287 (operands are different enum types)
        # for C enumerators even after both are cast to int, the cast that silences it
        # on later compilers, which keep the check. Not wrapped in
        # $<COMPILE_LANGUAGE:C>: Visual Studio generators evaluate that as CXX for
        # every source of a target that has C++ sources.
        if(
            CMAKE_C_COMPILER_ID STREQUAL "MSVC"
            AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 19.44
            AND CMAKE_C_COMPILER_VERSION VERSION_LESS 19.50
        )
            target_compile_options(dsd-neo_warning_options INTERFACE /wd5287)
        endif()
    endif()
    if(DSD_WARNINGS_AS_ERRORS)
        if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
            target_compile_options(dsd-neo_warning_options INTERFACE -Werror)
            target_link_options(
                dsd-neo_warning_options
                INTERFACE "$<${_dsd_linkable_target}:-Werror>"
            )
        elseif(MSVC)
            target_compile_options(dsd-neo_warning_options INTERFACE /WX)
            target_link_options(
                dsd-neo_warning_options
                INTERFACE "$<${_dsd_linkable_target}:/WX>"
            )
        endif()
    endif()
endif()

add_library(dsd-neo_sanitizers INTERFACE)
target_link_libraries(
    dsd-neo_sanitizers
    INTERFACE dsd-neo_safe_api dsd-neo_sanitizer_options
)
add_library(dsd-neo_hardening INTERFACE)
target_link_libraries(
    dsd-neo_hardening
    INTERFACE dsd-neo_sanitizers dsd-neo_hardening_options
)
add_library(dsd-neo_warnings INTERFACE)
target_link_libraries(
    dsd-neo_warnings
    INTERFACE dsd-neo_hardening dsd-neo_warning_options
)

# stderr's line state (include/dsd-neo/platform/console_line.h): DSD_FPRINTF() and the logger write stderr through
# it, so every target that takes the safe API links it. A leaf: the C library only (its lock is stderr's own).
add_library(dsd-neo_console_line STATIC src/platform/console_line.c)
target_include_directories(
    dsd-neo_console_line
    PUBLIC ${PROJECT_SOURCE_DIR}/include
)
target_link_libraries(dsd-neo_console_line PRIVATE dsd-neo_warning_options)
# The same feature definition as dsd-neo_safe_api: glibc declares fwrite_unlocked() under it, also when a build asks
# for a strict POSIX level (-D_POSIX_C_SOURCE).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    target_compile_definitions(dsd-neo_console_line PRIVATE _GNU_SOURCE)
endif()
if(DSD_ENABLE_TSAN AND CMAKE_BUILD_TYPE MATCHES "Debug")
    # ThreadSanitizer does not see the C library's stream lock the leaf takes; console_line.c marks it for TSan.
    target_compile_definitions(dsd-neo_console_line PRIVATE DSD_CONSOLE_TSAN=1)
endif()
target_link_libraries(dsd-neo_safe_api INTERFACE dsd-neo_console_line)

#
# Global optimization knobs for Release-like builds
# Place early so they affect subsequently created targets
#

# Optional fast-math across all targets (use with care)
if(DSD_ENABLE_FAST_MATH)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        add_compile_options(
            $<$<COMPILE_LANGUAGE:C>:-ffast-math>
            $<$<COMPILE_LANGUAGE:C>:-fno-math-errno>
            $<$<COMPILE_LANGUAGE:CXX>:-ffast-math>
            $<$<COMPILE_LANGUAGE:CXX>:-fno-math-errno>
        )
    elseif(MSVC)
        # Wait for the per-source and per-target IEEE exceptions before
        # choosing /fp:fast; conflicting /fp modes produce MSVC D9025.
        include(MsvcFastMath)
        cmake_language(DEFER CALL dsd_msvc_fast_math "${PROJECT_SOURCE_DIR}")
    endif()
endif()

# Host CPU tuning for Release-like configs (non-portable binaries). Directory
# scoped so every module and the embedded PFFFT get it; skipped when cross
# compiling or when the user's flags already pick a target ISA.
include(NativeArch)
dsd_native_arch_apply("${DSD_ENABLE_NATIVE}")

# Optional LTO/IPO for Release/RelWithDebInfo (when supported)
if(DSD_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _ipo_ok OUTPUT _ipo_msg)
    if(_ipo_ok)
        # Affect targets created after this point for Release-like configs
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)
    else()
        message(STATUS "IPO/LTO not supported: ${_ipo_msg}")
    endif()
endif()

#use cmake option -DCOLORS=OFF to disable color output (ncurses)
option(COLORS "Build with Colors Enabled" ON)

#use cmake option -DCOLORSLOGS=OFF to disable color output (terminal/logs)
option(COLORSLOGS "Enable colored terminal/log output" ON)

#use cmake option -DPVC=ON to enable Provoice Conventional Frame Sync
option(PVC "Build with Provoice Conventional Frame Sync Enabled" OFF)

#use cmake option -DLZ=ON to enable LimaZulu Requested NXDN Tweaks
option(LZ "Build with new LimaZulu Requested NXDN Tweaks Enabled" OFF)

#use cmake option -DSID=ON to enable P25p1 Soft ID decoding -- Experimental
option(SID "Build with P25p1 LSD/Soft ID Enabled" OFF)

include(git_revision)
# Gather git info: semantic-like tag and short hash
get_git_head_revision(GIT_REFSPEC GIT_HASH)
git_describe(GIT_TAG --tags --match "v[0-9]*.[0-9]*.[0-9]*")

# Sanitize/fallbacks for non-git tarballs or archives
if("${GIT_TAG}" MATCHES "NOTFOUND" OR "${GIT_TAG}" STREQUAL "")
    set(GIT_TAG "v${PROJECT_VERSION}")
endif()
if("${GIT_HASH}" MATCHES "NOTFOUND" OR "${GIT_HASH}" STREQUAL "")
    set(GIT_HASH "unknown")
else()
    string(SUBSTRING "${GIT_HASH}" 0 7 GIT_HASH_SHORT)
    set(GIT_HASH "${GIT_HASH_SHORT}")
endif()

# Dependencies
find_package(LibSndFile REQUIRED)
find_package(OpenSSL 3.0 REQUIRED)

# Require mbelib-neo 2.6.16+. Its ABI provides the
# soft-decision frame decode and result-based processing APIs used by dsd-neo,
# and 2.2 follows TIA-102.BABA-1 for AMBE 2450 erasures and repeats with
# deterministic mute noise. 2.3 synthesizes speech at the reference level, so
# float PCM is int16 / 7 as documented; the vocoder scales it to the int16
# scale of the voice buffers, which would clip with 2.2's 17 dB hotter speech.
# 2.5 adds the TETRA full-rate speech decoder (mbe_tetraDecodeFrame) that
# plays TETRA voice. 2.6 replaces disputed implementation portions and installs
# the component notices and unresolved licensing disclosures shipped with DSD.
# 2.6.16 adds the soft-decision frame decoders' verdict
# (MBE_PROCESS_FLAG_SOFT_REJECTED), which saved frames carry to replay; an
# older library refuses a result that carries it.
set(_DSD_MBE_REQUIRED_VERSION 2.6.16)
find_package(mbe-neo ${_DSD_MBE_REQUIRED_VERSION} CONFIG REQUIRED)
if(ANDROID AND TARGET mbe_neo::mbe_static)
    # Every shared library an Android app uses has to be bundled into the APK
    # and loaded by name; link mbe-neo statically so there is one less.
    set(_DSD_MBE_PACKAGE_TARGET mbe_neo::mbe_static)
    # The static mbe-neo carries its own pffft-neo objects, which define the
    # names dsd-neo's copy (cmake/Pffft.cmake) defines, and the linker takes
    # the first archive that defines a name for every caller. dsd-neo's copy
    # goes ahead of mbe-neo on every link line, so the program holds the
    # revision dsd-neo pins and its SBOM records. Requiring a function that
    # dsd-neo's pffft.c defines turns a link that took first a mbe-neo copy
    # without it (2.6.15's) into a duplicate-definition error; mbe-neo 2.6.16
    # embeds the revision dsd-neo pins, so either order links the same code.
    add_library(dsd-neo_mbe_link INTERFACE)
    target_link_libraries(
        dsd-neo_mbe_link
        INTERFACE dsd-neo_pffft mbe_neo::mbe_static
    )
    target_link_options(
        dsd-neo_mbe_link
        INTERFACE "LINKER:-u,pffft_internal_x86_probe"
    )
    set(MBE_LINK_TARGET dsd-neo_mbe_link)
elseif(TARGET mbe_neo::mbe_shared)
    set(_DSD_MBE_PACKAGE_TARGET mbe_neo::mbe_shared)
    set(MBE_LINK_TARGET mbe_neo::mbe_shared)
else()
    message(
        FATAL_ERROR
        "mbe-neo package found but exported targets are missing"
    )
endif()
# Test and analyzer targets compile some mbe-consuming sources directly, so
# retain the package include root independently of link propagation.
get_target_property(
    _MBE_TARGET_INCLUDE_DIRS
    ${_DSD_MBE_PACKAGE_TARGET}
    INTERFACE_INCLUDE_DIRECTORIES
)
if(NOT _MBE_TARGET_INCLUDE_DIRS)
    message(
        FATAL_ERROR
        "mbe-neo package found but its exported target has no include directories"
    )
endif()

include(CheckCSourceCompiles)
set(_DSD_SAVED_CMAKE_REQUIRED_INCLUDES "${CMAKE_REQUIRED_INCLUDES}")
set(_DSD_SAVED_CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")
if(DEFINED CMAKE_TRY_COMPILE_TARGET_TYPE)
    set(_DSD_HAD_CMAKE_TRY_COMPILE_TARGET_TYPE TRUE)
    set(_DSD_SAVED_CMAKE_TRY_COMPILE_TARGET_TYPE
        "${CMAKE_TRY_COMPILE_TARGET_TYPE}"
    )
endif()
set(CMAKE_REQUIRED_INCLUDES ${_MBE_TARGET_INCLUDE_DIRS})
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    string(APPEND CMAKE_REQUIRED_FLAGS " -Werror=implicit-function-declaration")
endif()
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
unset(DSD_HAVE_MBE_NEO_SOFT_API CACHE)
check_c_source_compiles(
    [[
#include <stddef.h>
#include <stdint.h>
#include <mbelib-neo/mbelib.h>

int main(void) {
    const mbe_soft_bit imbe_soft[8][23] = {{{0}}};
    const mbe_soft_bit ambe_soft[4][24] = {{{0}}};
    const mbe_soft_bit imbe7100_soft[7][24] = {{{0}}};
    const char imbe_fr[8][23] = {{0}};
    const char imbe7100_fr[7][24] = {{0}};
    const char ambe_fr[4][24] = {{0}};
    char encoded_ambe_fr[4][24] = {{0}};
    char imbe_d[88] = {0};
    char ambe_d[49] = {0};
    char err_str[16] = {0};
    float audio[160] = {0.0f};
    mbe_parms cur = {0};
    mbe_parms prev = {0};
    mbe_parms prev_enhanced = {0};
    mbe_process_result result;

    mbe_initProcessResult(&result);
    result.c0_errors = 0;
    result.total_errors = 0;
    result.flags = MBE_PROCESS_FLAG_SOFT_INPUT | MBE_PROCESS_FLAG_PROVOICE | MBE_PROCESS_FLAG_SOFT_REJECTED;
    (void)mbe_decodeImbe7200x4400Frame(imbe_fr, imbe_d, &result);
    (void)mbe_decodeImbe7100x4400Frame(imbe7100_fr, imbe_d, &result);
    (void)mbe_decodeAmbe3600x2450Frame(ambe_fr, ambe_d, &result);
    (void)mbe_decodeAmbe3600x2400Frame(ambe_fr, ambe_d, &result);
    (void)mbe_decodeImbe7200x4400SoftFrame(imbe_soft, imbe_d, &result);
    (void)mbe_decodeImbe7100x4400SoftFrame(imbe7100_soft, imbe_d, &result);
    (void)mbe_decodeAmbe3600x2450SoftFrame(ambe_soft, ambe_d, &result);
    (void)mbe_decodeAmbe3600x2400SoftFrame(ambe_soft, ambe_d, &result);
    (void)mbe_processImbe4400Dataf(audio, &result, imbe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe2450Dataf(audio, &result, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe2400Dataf(audio, &result, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe3600x2450Framef(audio, &result, ambe_fr, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe3600x2450SoftFramef(audio, &result, ambe_soft, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe3600x2400Framef(audio, &result, ambe_fr, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_processAmbe3600x2400SoftFramef(audio, &result, ambe_soft, ambe_d, &cur, &prev, &prev_enhanced);
    (void)mbe_encodeAmbe3600x2400Frame(ambe_d, encoded_ambe_fr);
    mbe_synthesizeSilencef(audio);
    mbe_formatProcessResult(err_str, sizeof(err_str), &result);
    {
        const uint8_t tetra_bits[MBE_TETRA_FRAME_BITS] = {0};
        int16_t tetra_pcm[MBE_TETRA_FRAME_SAMPLES] = {0};
        mbe_tetra_decoder* tetra = mbe_tetraDecoderAlloc();
        (void)mbe_tetraDecodeFrame(tetra, tetra_bits, 0, tetra_pcm);
        mbe_tetraDecoderReset(tetra);
        mbe_tetraDecoderFree(tetra);
    }
    return (int)(sizeof(mbe_soft_bit) + sizeof(mbe_process_result));
}
]]
    DSD_HAVE_MBE_NEO_SOFT_API
)
set(CMAKE_REQUIRED_INCLUDES "${_DSD_SAVED_CMAKE_REQUIRED_INCLUDES}")
set(CMAKE_REQUIRED_FLAGS "${_DSD_SAVED_CMAKE_REQUIRED_FLAGS}")
if(_DSD_HAD_CMAKE_TRY_COMPILE_TARGET_TYPE)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE
        "${_DSD_SAVED_CMAKE_TRY_COMPILE_TARGET_TYPE}"
    )
else()
    unset(CMAKE_TRY_COMPILE_TARGET_TYPE)
endif()
unset(_DSD_HAD_CMAKE_TRY_COMPILE_TARGET_TYPE)
unset(_DSD_SAVED_CMAKE_TRY_COMPILE_TARGET_TYPE)
unset(_DSD_SAVED_CMAKE_REQUIRED_INCLUDES)
unset(_DSD_SAVED_CMAKE_REQUIRED_FLAGS)
if(NOT DSD_HAVE_MBE_NEO_SOFT_API)
    message(
        FATAL_ERROR
        "mbe-neo 2.6.16+ with the soft-decision/result and TETRA decoder APIs is required; update mbelib-neo"
    )
endif()
if(ANDROID AND (DSD_ANDROID_VENDORED_RTLSDR OR DSD_ENABLE_AIRSPY))
    add_subdirectory(
        android/third_party
        "${CMAKE_BINARY_DIR}/android-third-party"
    )
endif()
if(DSD_ENABLE_RTLSDR AND NOT DSD_ANDROID_VENDORED_RTLSDR)
    find_package(RTLSDR)
endif()

if(DSD_ENABLE_SOAPYSDR)
    find_package(SoapySDR ${DSD_SOAPYSDR_MIN_VERSION} CONFIG QUIET)
endif()

set(DSD_HAS_AIRSPY OFF)
if(DSD_ENABLE_AIRSPY)
    if(NOT TARGET Airspy::Airspy)
        find_package(Airspy QUIET)
    endif()
    if(Airspy_FOUND)
        set(DSD_HAS_AIRSPY ON)
    endif()
endif()
if(DSD_REQUIRE_AIRSPY AND (NOT DSD_ENABLE_AIRSPY OR NOT DSD_HAS_AIRSPY))
    message(
        FATAL_ERROR
        "Native Airspy was required. Enable DSD_ENABLE_AIRSPY and install libairspy."
    )
endif()
message(
    STATUS
    "Airspy backend enabled: ${DSD_ENABLE_AIRSPY} (available: ${DSD_HAS_AIRSPY})"
)

set(DSD_HAS_RTLSDR OFF)
if(DSD_ENABLE_RTLSDR AND RTLSDR_FOUND)
    set(DSD_HAS_RTLSDR ON)
endif()

set(DSD_HAS_SOAPYSDR OFF)
if(DSD_ENABLE_SOAPYSDR)
    if(TARGET SoapySDR OR TARGET SoapySDR::SoapySDR)
        set(DSD_HAS_SOAPYSDR ON)
    endif()
endif()

if(DSD_REQUIRE_RTLSDR AND NOT DSD_ENABLE_RTLSDR)
    message(FATAL_ERROR "DSD_REQUIRE_RTLSDR=ON requires DSD_ENABLE_RTLSDR=ON.")
endif()

if(DSD_REQUIRE_SOAPYSDR AND NOT DSD_ENABLE_SOAPYSDR)
    message(
        FATAL_ERROR
        "DSD_REQUIRE_SOAPYSDR=ON requires DSD_ENABLE_SOAPYSDR=ON."
    )
endif()

if(DSD_REQUIRE_RTLSDR AND NOT DSD_HAS_RTLSDR)
    message(
        FATAL_ERROR
        "RTL-SDR backend was required but not found. Install librtlsdr or disable DSD_REQUIRE_RTLSDR."
    )
endif()

if(DSD_REQUIRE_SOAPYSDR AND NOT DSD_HAS_SOAPYSDR)
    message(
        FATAL_ERROR
        "SoapySDR backend was required but SoapySDR >= ${DSD_SOAPYSDR_MIN_VERSION} was not found. "
        "Install a supported SoapySDR development package or disable DSD_REQUIRE_SOAPYSDR."
    )
endif()

if(DSD_ENABLE_RTLSDR AND NOT DSD_HAS_RTLSDR AND NOT DSD_REQUIRE_RTLSDR)
    message(
        STATUS
        "RTL-SDR not found; building without RTL-SDR backend (set DSD_REQUIRE_RTLSDR=ON to fail)."
    )
endif()

if(DSD_ENABLE_SOAPYSDR AND NOT DSD_HAS_SOAPYSDR AND NOT DSD_REQUIRE_SOAPYSDR)
    message(
        STATUS
        "SoapySDR >= ${DSD_SOAPYSDR_MIN_VERSION} not found; building without SoapySDR backend "
        "(set DSD_REQUIRE_SOAPYSDR=ON to fail)."
    )
endif()

# The radio pipeline builds without an SDR library: rtl_device.cpp carries
# complete rtlsdr_* stubs when USE_RTLSDR is undefined, so rtl_tcp (plain BSD
# sockets) and radio-path I/Q replay still work while real USB opens fail
# cleanly. Forcing it on is how targets with no SDR library (Android) keep
# network SDR input.
set(DSD_HAS_RADIO OFF)
if(
    DSD_HAS_RTLSDR
    OR DSD_HAS_SOAPYSDR
    OR DSD_HAS_AIRSPY
    OR DSD_FORCE_RADIO_PIPELINE
)
    set(DSD_HAS_RADIO ON)
endif()

message(
    STATUS
    "RTL-SDR backend enabled: ${DSD_ENABLE_RTLSDR} (available: ${DSD_HAS_RTLSDR})"
)
message(
    STATUS
    "SoapySDR backend enabled: ${DSD_ENABLE_SOAPYSDR} (available: ${DSD_HAS_SOAPYSDR})"
)
message(
    STATUS
    "Radio pipeline available: ${DSD_HAS_RADIO} (forced: ${DSD_FORCE_RADIO_PIPELINE})"
)

# Curses library selection:
# - Windows: PDCurses
# - POSIX: ncurses via CMake's FindCurses
if(DSD_ENABLE_TERMINAL_UI)
    if(WIN32)
        find_package(PDCurses REQUIRED)
        set(CURSES_LIBRARIES PDCurses::PDCurses)
        set(CURSES_INCLUDE_DIRS ${PDCURSES_INCLUDE_DIRS})
        add_compile_definitions(DSD_USE_PDCURSES)
        include(CheckCSourceCompiles)
        set(_CMAKE_REQUIRED_DEFINITIONS_SAVE "${CMAKE_REQUIRED_DEFINITIONS}")
        set(_CMAKE_REQUIRED_INCLUDES_SAVE "${CMAKE_REQUIRED_INCLUDES}")
        set(_CMAKE_REQUIRED_LIBRARIES_SAVE "${CMAKE_REQUIRED_LIBRARIES}")
        set(CMAKE_REQUIRED_DEFINITIONS -DPDC_WIDE)
        set(CMAKE_REQUIRED_INCLUDES ${PDCURSES_INCLUDE_DIRS})
        set(CMAKE_REQUIRED_LIBRARIES PDCurses::PDCurses)
        unset(DSD_HAS_PDCURSES_WIDE_API CACHE)
        check_c_source_compiles(
            "
            #include <wchar.h>
            #include <curses.h>
            int main(void) {
                static const wchar_t glyph[] = {0x2588, 0};
                return addwstr(glyph);
            }
        "
            DSD_HAS_PDCURSES_WIDE_API
        )
        set(CMAKE_REQUIRED_DEFINITIONS "${_CMAKE_REQUIRED_DEFINITIONS_SAVE}")
        set(CMAKE_REQUIRED_INCLUDES "${_CMAKE_REQUIRED_INCLUDES_SAVE}")
        set(CMAKE_REQUIRED_LIBRARIES "${_CMAKE_REQUIRED_LIBRARIES_SAVE}")
        unset(_CMAKE_REQUIRED_DEFINITIONS_SAVE)
        unset(_CMAKE_REQUIRED_INCLUDES_SAVE)
        unset(_CMAKE_REQUIRED_LIBRARIES_SAVE)
        if(DSD_HAS_PDCURSES_WIDE_API)
            add_compile_definitions(DSD_HAS_PDCURSES_WIDE_API=1 PDC_WIDE)
        endif()
        message(STATUS "Curses backend: PDCurses")
        message(
            STATUS
            "PDCurses wide-character API: ${DSD_HAS_PDCURSES_WIDE_API}"
        )
    else()
        # macOS ships no libncursesw, so CURSES_NEED_WIDE makes FindCurses miss
        # the wide library, fall through to its plain-curses branch, and skip
        # the header search there - configure then fails with a bare "Could NOT
        # find Curses (missing: CURSES_INCLUDE_PATH)". Point it at a wide
        # ncurses when the host has one - Homebrew keeps its keg-only, so that
        # prefix is not on any default search path - and otherwise drop the
        # requirement and take the SDK's unified libncurses. See
        # cmake/macos_curses.cmake for the whole story.
        set(_dsd_curses_saved_prefix_path "${CMAKE_PREFIX_PATH}")
        if(APPLE AND CURSES_NEED_WIDE)
            include(macos_curses)
            find_library(DSD_NCURSESW_LIBRARY NAMES ncursesw)
            mark_as_advanced(DSD_NCURSESW_LIBRARY)

            set(_dsd_curses_prefixes "")
            find_program(DSD_BREW_EXECUTABLE brew)
            mark_as_advanced(DSD_BREW_EXECUTABLE)
            if(DSD_BREW_EXECUTABLE)
                # Reports the keg for a custom Homebrew prefix too, and prints
                # the path a formula would take even when it is not installed,
                # which the plan then rejects for having no headers.
                execute_process(
                    COMMAND "${DSD_BREW_EXECUTABLE}" --prefix ncurses
                    OUTPUT_VARIABLE _dsd_brew_ncurses
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET
                )
                if(_dsd_brew_ncurses)
                    list(APPEND _dsd_curses_prefixes "${_dsd_brew_ncurses}")
                endif()
                unset(_dsd_brew_ncurses)
            endif()
            # brew is not always on PATH - IDE-driven and non-login shells lose
            # it - so the standard prefixes are probed directly as well.
            if(DEFINED ENV{HOMEBREW_PREFIX})
                list(
                    APPEND _dsd_curses_prefixes
                    "$ENV{HOMEBREW_PREFIX}/opt/ncurses"
                )
            endif()
            list(
                APPEND _dsd_curses_prefixes
                "/opt/homebrew/opt/ncurses"
                "/usr/local/opt/ncurses"
            )
            list(REMOVE_DUPLICATES _dsd_curses_prefixes)

            dsd_neo_macos_curses_plan(
                NCURSESW_LIBRARY "${DSD_NCURSESW_LIBRARY}"
                PREFIXES ${_dsd_curses_prefixes}
                OUT_NEED_WIDE _dsd_curses_need_wide
                OUT_PREFIX _dsd_curses_prefix
                OUT_REASON _dsd_curses_reason
            )
            set(CURSES_NEED_WIDE ${_dsd_curses_need_wide})
            if(_dsd_curses_prefix)
                list(PREPEND CMAKE_PREFIX_PATH "${_dsd_curses_prefix}")
            endif()
            message(STATUS "Curses: ${_dsd_curses_reason}")
            unset(_dsd_curses_prefixes)
            unset(_dsd_curses_need_wide)
            unset(_dsd_curses_prefix)
            unset(_dsd_curses_reason)
        endif()
        find_package(Curses REQUIRED)
        # A keg-only prefix is for curses alone; leaving it on CMAKE_PREFIX_PATH
        # would offer it to every find_package below.
        set(CMAKE_PREFIX_PATH "${_dsd_curses_saved_prefix_path}")
        unset(_dsd_curses_saved_prefix_path)
        # Our code includes <curses.h>, so it must resolve to the wide header
        # that matches libncursesw. Some installs have no top-level curses.h,
        # and openSUSE's top-level one is the narrow header (the wide one lives
        # in ncursesw/), so add the ncursesw subdir whenever it exists.
        if(CURSES_NEED_WIDE)
            foreach(_curses_inc IN LISTS CURSES_INCLUDE_DIRS)
                if(EXISTS "${_curses_inc}/ncursesw/curses.h")
                    list(APPEND CURSES_INCLUDE_DIRS "${_curses_inc}/ncursesw")
                endif()
            endforeach()
            list(REMOVE_DUPLICATES CURSES_INCLUDE_DIRS)
        endif()
        message(STATUS "Curses backend: ncurses")
    endif()
else()
    set(CURSES_INCLUDE_DIRS "")
    set(CURSES_LIBRARIES "")
    set(DSD_HAS_PDCURSES_WIDE_API OFF)
    message(STATUS "Terminal UI disabled: curses discovery skipped")
endif()

find_package(CODEC2)
find_package(CURL 7.56.0)
find_package(EXPAT)

# Catch the contradictory pair explicitly: CMAKE_DISABLE_FIND_PACKAGE_* is the
# off switch (tools/install_linux.sh drives Codec2 that way), so pairing it with
# a require option would otherwise fail below with a misleading "not found".
if(DSD_REQUIRE_CODEC2 AND CMAKE_DISABLE_FIND_PACKAGE_CODEC2)
    message(
        FATAL_ERROR
        "DSD_REQUIRE_CODEC2=ON conflicts with CMAKE_DISABLE_FIND_PACKAGE_CODEC2=ON."
    )
endif()

if(DSD_REQUIRE_CURL AND CMAKE_DISABLE_FIND_PACKAGE_CURL)
    message(
        FATAL_ERROR
        "DSD_REQUIRE_CURL=ON conflicts with CMAKE_DISABLE_FIND_PACKAGE_CURL=ON."
    )
endif()

if(DSD_REQUIRE_EXPAT AND CMAKE_DISABLE_FIND_PACKAGE_EXPAT)
    message(
        FATAL_ERROR
        "DSD_REQUIRE_EXPAT=ON conflicts with CMAKE_DISABLE_FIND_PACKAGE_EXPAT=ON."
    )
endif()

# Normalize to ON/OFF so the status lines below stay greppable; the find modules
# report found-ness in their own spellings.
set(DSD_HAS_CODEC2 OFF)
if(CODEC2_FOUND)
    set(DSD_HAS_CODEC2 ON)
endif()

set(DSD_HAS_CURL OFF)
if(CURL_FOUND)
    set(DSD_HAS_CURL ON)
endif()

set(DSD_HAS_EXPAT OFF)
if(EXPAT_FOUND)
    set(DSD_HAS_EXPAT ON)
endif()

if(DSD_REQUIRE_CODEC2 AND NOT DSD_HAS_CODEC2)
    message(
        FATAL_ERROR
        "Codec2 was required but not found. Install a Codec2 development package or disable DSD_REQUIRE_CODEC2."
    )
endif()

if(DSD_REQUIRE_CURL AND NOT DSD_HAS_CURL)
    message(
        FATAL_ERROR
        "libcurl >= 7.56.0 was required but not found. Install a libcurl development package or disable DSD_REQUIRE_CURL."
    )
endif()

if(DSD_REQUIRE_EXPAT AND NOT DSD_HAS_EXPAT)
    message(
        FATAL_ERROR
        "expat was required but not found. Install an expat development package or disable DSD_REQUIRE_EXPAT."
    )
endif()

# All three degrade silently when absent and the binary still links: M17 simply
# stops emitting voice, rdio uploads disappear, and RadioReference import
# disappears. Report either way so a build that quietly lost one is visible in
# the configure log.
message(STATUS "Codec2 available: ${DSD_HAS_CODEC2} (M17 voice)")
message(STATUS "libcurl available: ${DSD_HAS_CURL} (rdio API uploads)")
message(STATUS "expat available: ${DSD_HAS_EXPAT} (RadioReference import)")

# Audio backend selection
set(DSD_AUDIO_BACKEND
    "auto"
    CACHE STRING
    "Audio backend: auto|pulse|portaudio|aaudio|none"
)
set_property(
    CACHE DSD_AUDIO_BACKEND
    PROPERTY STRINGS auto pulse portaudio aaudio none
)

# Deprecated alias kept for existing scripts and CI invocations.
option(DSD_USE_PORTAUDIO "Deprecated: use DSD_AUDIO_BACKEND=portaudio" OFF)
if(DSD_USE_PORTAUDIO)
    if(DSD_AUDIO_BACKEND STREQUAL "auto")
        message(
            WARNING
            "DSD_USE_PORTAUDIO is deprecated; use -DDSD_AUDIO_BACKEND=portaudio instead."
        )
        set(DSD_AUDIO_BACKEND "portaudio")
    else()
        # Never silently: a stale -DDSD_USE_PORTAUDIO=ON in a caller's script would
        # otherwise look honoured while a different backend was built.
        message(
            WARNING
            "DSD_USE_PORTAUDIO=ON is ignored because DSD_AUDIO_BACKEND was set explicitly to "
            "'${DSD_AUDIO_BACKEND}'. Drop the deprecated option."
        )
    endif()
endif()

# "auto": PortAudio on Windows (no PulseAudio available), PulseAudio elsewhere.
if(DSD_AUDIO_BACKEND STREQUAL "auto")
    if(WIN32)
        set(DSD_AUDIO_BACKEND "portaudio")
    else()
        set(DSD_AUDIO_BACKEND "pulse")
    endif()
endif()

if(NOT DSD_AUDIO_BACKEND MATCHES "^(pulse|portaudio|aaudio|none)$")
    message(
        FATAL_ERROR
        "Unknown DSD_AUDIO_BACKEND '${DSD_AUDIO_BACKEND}' (expected auto|pulse|portaudio|aaudio|none)"
    )
endif()
if(WIN32 AND DSD_AUDIO_BACKEND STREQUAL "pulse")
    message(FATAL_ERROR "DSD_AUDIO_BACKEND=pulse is not supported on Windows")
endif()
if(DSD_AUDIO_BACKEND STREQUAL "aaudio" AND NOT ANDROID)
    message(FATAL_ERROR "DSD_AUDIO_BACKEND=aaudio requires an Android build")
endif()

if(DSD_AUDIO_BACKEND STREQUAL "portaudio")
    find_package(PortAudio REQUIRED)
    add_compile_definitions(DSD_USE_PORTAUDIO)
    message(STATUS "Audio backend: PortAudio")
elseif(DSD_AUDIO_BACKEND STREQUAL "pulse")
    find_package(PulseAudio REQUIRED)
    message(STATUS "Audio backend: PulseAudio")
elseif(DSD_AUDIO_BACKEND STREQUAL "aaudio")
    message(STATUS "Audio backend: AAudio")
else()
    message(STATUS "Audio backend: none (device audio is a no-op sink)")
endif()

set(_PUBLIC_INCLUDES ${LIBSNDFILE_INCLUDE_DIR} ${_MBE_TARGET_INCLUDE_DIRS})

# Audio backend includes and libraries
set(AUDIO_SYSTEM_LIBS "")
set(AUDIO_LIBS "")
if(DSD_AUDIO_BACKEND STREQUAL "portaudio")
    list(APPEND _PUBLIC_INCLUDES ${PORTAUDIO_INCLUDE_DIRS})
    set(AUDIO_LIBS ${PORTAUDIO_LIBRARY})
    if(WIN32)
        list(APPEND AUDIO_SYSTEM_LIBS winmm ole32 uuid setupapi)
    endif()
elseif(DSD_AUDIO_BACKEND STREQUAL "pulse")
    list(APPEND _PUBLIC_INCLUDES ${PULSEAUDIO_INCLUDE_DIRS})
    set(AUDIO_LIBS ${PULSEAUDIO_LIBRARY})
elseif(DSD_AUDIO_BACKEND STREQUAL "aaudio")
    set(AUDIO_LIBS aaudio)
endif()

set(LIBS ${MBE_LINK_TARGET} ${LIBSNDFILE_LIBRARIES} ${AUDIO_LIBS})

# -----------------------------------------------------------------------------
# Optional feature interface targets
#
# These INTERFACE libraries carry compile definitions and include paths for
# optional features. Link them only to targets that require the feature,
# avoiding global add_definitions() that leak into unrelated libraries/tests.
# -----------------------------------------------------------------------------

add_library(dsd-neo_feature_colors INTERFACE)
target_compile_definitions(
    dsd-neo_feature_colors
    INTERFACE $<$<BOOL:${COLORS}>:PRETTY_COLORS>
)

add_library(dsd-neo_feature_colors_logs INTERFACE)
target_compile_definitions(
    dsd-neo_feature_colors_logs
    INTERFACE $<$<BOOL:${COLORSLOGS}>:PRETTY_COLORS_LOGS>
)

add_library(dsd-neo_feature_pvc INTERFACE)
target_compile_definitions(
    dsd-neo_feature_pvc
    INTERFACE $<$<BOOL:${PVC}>:PVCONVENTIONAL>
)

add_library(dsd-neo_feature_lz INTERFACE)
target_compile_definitions(
    dsd-neo_feature_lz
    INTERFACE $<$<BOOL:${LZ}>:LIMAZULUTWEAKS>
)

add_library(dsd-neo_feature_sid INTERFACE)
target_compile_definitions(
    dsd-neo_feature_sid
    INTERFACE $<$<BOOL:${SID}>:SOFTID>
)

add_library(dsd-neo_feature_radio INTERFACE)
target_compile_definitions(
    dsd-neo_feature_radio
    INTERFACE $<$<BOOL:${DSD_HAS_RADIO}>:USE_RADIO>
)

add_library(dsd-neo_feature_airspy INTERFACE)
if(DSD_HAS_AIRSPY)
    target_compile_definitions(dsd-neo_feature_airspy INTERFACE USE_AIRSPY)
    if(ANDROID)
        target_compile_definitions(
            dsd-neo_feature_airspy
            INTERFACE USE_AIRSPY_OPEN_FD
        )
    endif()
    target_link_libraries(dsd-neo_feature_airspy INTERFACE Airspy::Airspy)
endif()

add_library(dsd-neo_feature_soapy INTERFACE)
if(DSD_HAS_SOAPYSDR)
    target_compile_definitions(dsd-neo_feature_soapy INTERFACE USE_SOAPYSDR)
    if(TARGET SoapySDR)
        target_link_libraries(dsd-neo_feature_soapy INTERFACE SoapySDR)
    elseif(TARGET SoapySDR::SoapySDR)
        target_link_libraries(
            dsd-neo_feature_soapy
            INTERFACE SoapySDR::SoapySDR
        )
    endif()
endif()

set(DSD_HAVE_LIBUSB OFF)
if(DSD_HAS_RTLSDR)
    find_package(Threads)
    list(APPEND LIBS ${RTLSDR_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT})
    list(APPEND _PUBLIC_INCLUDES ${RTLSDR_INCLUDE_DIRS})

    # Interface target for USE_RTLSDR compile definition, and the library: what
    # links it (the radio library, PUBLIC) brings librtlsdr after itself on the
    # link line, which a linker that drops unneeded libraries (GNU ld
    # --as-needed) requires, as the Airspy and SoapySDR feature targets do.
    add_library(dsd-neo_feature_rtlsdr INTERFACE)
    target_compile_definitions(dsd-neo_feature_rtlsdr INTERFACE USE_RTLSDR)
    target_link_libraries(
        dsd-neo_feature_rtlsdr
        INTERFACE ${RTLSDR_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT}
    )
    target_include_directories(
        dsd-neo_feature_rtlsdr
        SYSTEM
        INTERFACE ${RTLSDR_INCLUDE_DIRS}
    )

    # Detect optional entry points in the librtlsdr being linked:
    # - rtlsdr_set_bias_tee, absent from older releases
    # - rtlsdr_open_fd, a project patch carried only by the vendored Android tree
    if(DSD_ANDROID_VENDORED_RTLSDR)
        # The vendored library is built from this tree, so it does not exist yet
        # and a link probe cannot run. Header and implementation are the same
        # snapshot, so the declaration is the answer.
        unset(HAVE_RTLSDR_BIAS_TEE CACHE)
        unset(HAVE_RTLSDR_OPEN_FD CACHE)
        file(READ "${RTLSDR_INCLUDE_DIRS}/rtl-sdr.h" _DSD_RTLSDR_HEADER)
        if(_DSD_RTLSDR_HEADER MATCHES "rtlsdr_set_bias_tee")
            set(HAVE_RTLSDR_BIAS_TEE ON)
        endif()
        if(_DSD_RTLSDR_HEADER MATCHES "rtlsdr_open_fd")
            set(HAVE_RTLSDR_OPEN_FD ON)
        endif()
        unset(_DSD_RTLSDR_HEADER)
    else()
        include(CheckSymbolExists)
        set(_CMAKE_REQUIRED_INCLUDES_SAVE "${CMAKE_REQUIRED_INCLUDES}")
        set(_CMAKE_REQUIRED_LIBRARIES_SAVE "${CMAKE_REQUIRED_LIBRARIES}")
        set(CMAKE_REQUIRED_INCLUDES ${RTLSDR_INCLUDE_DIRS})
        set(CMAKE_REQUIRED_LIBRARIES ${RTLSDR_LIBRARIES})
        unset(HAVE_RTLSDR_BIAS_TEE CACHE)
        unset(HAVE_RTLSDR_OPEN_FD CACHE)
        check_symbol_exists(
            rtlsdr_set_bias_tee
            "rtl-sdr.h"
            HAVE_RTLSDR_BIAS_TEE
        )
        check_symbol_exists(rtlsdr_open_fd "rtl-sdr.h" HAVE_RTLSDR_OPEN_FD)
        set(CMAKE_REQUIRED_INCLUDES "${_CMAKE_REQUIRED_INCLUDES_SAVE}")
        set(CMAKE_REQUIRED_LIBRARIES "${_CMAKE_REQUIRED_LIBRARIES_SAVE}")
        unset(_CMAKE_REQUIRED_INCLUDES_SAVE)
        unset(_CMAKE_REQUIRED_LIBRARIES_SAVE)
    endif()
    if(HAVE_RTLSDR_BIAS_TEE)
        target_compile_definitions(
            dsd-neo_feature_rtlsdr
            INTERFACE USE_RTLSDR_BIAS_TEE
        )
    endif()
    if(HAVE_RTLSDR_OPEN_FD)
        target_compile_definitions(
            dsd-neo_feature_rtlsdr
            INTERFACE USE_RTLSDR_OPEN_FD
        )
    elseif(ANDROID)
        # USB-OTG descriptor injection is the only way an app can reach a dongle,
        # so a librtlsdr without it makes the RTL-SDR backend dead weight. Fail
        # here rather than at link time, or at runtime on the device.
        message(
            FATAL_ERROR
            "librtlsdr on Android must provide rtlsdr_open_fd() for USB-OTG descriptor injection. "
            "Build the vendored tree with -DDSD_ANDROID_VENDORED_RTLSDR=ON, or disable the backend "
            "with -DDSD_ENABLE_RTLSDR=OFF (rtl_tcp still works via -DDSD_FORCE_RADIO_PIPELINE=ON)."
        )
    endif()

    # libusb for the USB identity and reset of a stalled dongle
    # (src/io/radio/rtl_usb_identity.cpp, private to dsd-neo_io_radio and its test
    # mirror): header, library and a link check for libusb_reset_device. Never on
    # Android, where the receiver is opened from a USB descriptor and the vendored
    # tree carries its own libusb; without it the unit is a stub (no recovery).
    if(NOT ANDROID AND NOT DSD_ANDROID_VENDORED_RTLSDR)
        find_package(Libusb)
        if(LIBUSB_FOUND)
            include(CheckSymbolExists)
            set(_CMAKE_REQUIRED_INCLUDES_SAVE "${CMAKE_REQUIRED_INCLUDES}")
            set(_CMAKE_REQUIRED_LIBRARIES_SAVE "${CMAKE_REQUIRED_LIBRARIES}")
            set(CMAKE_REQUIRED_INCLUDES ${LIBUSB_INCLUDE_DIR})
            set(CMAKE_REQUIRED_LIBRARIES ${LIBUSB_LIBRARY})
            unset(HAVE_LIBUSB_RESET_DEVICE CACHE)
            check_symbol_exists(
                libusb_reset_device
                "libusb.h"
                HAVE_LIBUSB_RESET_DEVICE
            )
            set(CMAKE_REQUIRED_INCLUDES "${_CMAKE_REQUIRED_INCLUDES_SAVE}")
            set(CMAKE_REQUIRED_LIBRARIES "${_CMAKE_REQUIRED_LIBRARIES_SAVE}")
            unset(_CMAKE_REQUIRED_INCLUDES_SAVE)
            unset(_CMAKE_REQUIRED_LIBRARIES_SAVE)
            if(HAVE_LIBUSB_RESET_DEVICE)
                set(DSD_HAVE_LIBUSB ON)
            endif()
        endif()
    endif()
else()
    # Provide a stub interface target so linking remains unconditional upstream
    add_library(dsd-neo_feature_rtlsdr INTERFACE)
endif()
message(STATUS "libusb for RTL-SDR stall recovery: ${DSD_HAVE_LIBUSB}")

if(DSD_HAS_CODEC2)
    list(APPEND LIBS ${CODEC2_LIBRARIES})

    # Interface target for USE_CODEC2 compile definition
    add_library(dsd-neo_feature_codec2 INTERFACE)
    target_compile_definitions(dsd-neo_feature_codec2 INTERFACE USE_CODEC2)
    target_include_directories(
        dsd-neo_feature_codec2
        SYSTEM
        INTERFACE ${CODEC2_INCLUDE_DIRS}
    )
else()
    # Provide a stub interface target so linking remains unconditional upstream
    add_library(dsd-neo_feature_codec2 INTERFACE)
endif()

if(DSD_HAS_CURL)
    add_library(dsd-neo_feature_curl INTERFACE)
    target_compile_definitions(dsd-neo_feature_curl INTERFACE USE_CURL)
    if(DSD_CURL_CA_BUNDLE)
        target_compile_definitions(
            dsd-neo_feature_curl
            INTERFACE DSD_CURL_CA_BUNDLE="${DSD_CURL_CA_BUNDLE}"
        )
    endif()
    target_link_libraries(dsd-neo_feature_curl INTERFACE CURL::libcurl)
else()
    add_library(dsd-neo_feature_curl INTERFACE)
endif()

if(DSD_HAS_EXPAT)
    add_library(dsd-neo_feature_expat INTERFACE)
    target_compile_definitions(dsd-neo_feature_expat INTERFACE USE_EXPAT)
    target_link_libraries(dsd-neo_feature_expat INTERFACE EXPAT::EXPAT)
else()
    add_library(dsd-neo_feature_expat INTERFACE)
endif()

if(AUDIO_SYSTEM_LIBS)
    list(APPEND LIBS ${AUDIO_SYSTEM_LIBS})
endif()

## Executable target is defined in apps/dsd-cli

# uninstall target
configure_file(
    "cmake/cmake_uninstall.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake"
    IMMEDIATE
    @ONLY
)

add_custom_target(
    uninstall
    COMMAND
        ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake
)

include(cmake/Pffft.cmake)
include(cmake/TetraCrypto.cmake)
include(cmake/MbelibNotices.cmake)

# Install license/notice files with binaries
install(
    FILES LICENSE COPYRIGHT THIRD_PARTY.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR}
    COMPONENT legal
)
install(
    DIRECTORY LICENSES/
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses
    COMPONENT legal
)
install(
    DIRECTORY legal/
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/legal
    COMPONENT legal
)
# mbelib's notice folder, without the other FFT's notice tree (MbelibNotices.cmake).
install(
    DIRECTORY ${DSD_MBELIB_NOTICE_DIRS}
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses/mbelib-neo
    COMPONENT legal
)
install(
    FILES ${DSD_MBELIB_NOTICE_FILES}
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses/mbelib-neo
    COMPONENT legal
)
install(
    FILES
        "${DSD_PFFFT_LICENSE_DIR}/pffft-neo-README.md"
        "${DSD_PFFFT_LICENSE_DIR}/pffft-neo-LICENSE.txt"
        "${DSD_PFFFT_LICENSE_DIR}/pffft-LICENSE.txt"
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses
    COMPONENT legal
)
install(
    FILES "${DSD_TETRA_CRYPTO_LICENSE_DIR}/tetra_crypto-LICENSE.txt"
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses
    COMPONENT legal
)
if(DSD_HAS_AIRSPY)
    install(
        FILES android/third_party/libairspy/LICENSE
        DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses
        RENAME libairspy-LICENSE.txt
        COMPONENT legal
    )
endif()
# The Qt frontend compiles the IBM Plex faces into its resource bundle, so the
# notice ships with whatever bundles the frontend rather than with a particular
# platform.
if(DSD_ENABLE_QT_UI)
    install(
        FILES src/ui/qt/fonts/IBMPlex-LICENSE.txt
        DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses
        RENAME ibm-plex-OFL-1.1.txt
        COMPONENT legal
    )
endif()

add_subdirectory(src/platform)
add_subdirectory(src/core)
add_subdirectory(src/dsp)
add_subdirectory(src/io)
add_subdirectory(src/runtime)
add_subdirectory(src/protocol)
add_subdirectory(src/crypto)
add_subdirectory(src/fec)
add_subdirectory(src/engine)
add_subdirectory(src/app_control)
if(DSD_ENABLE_API)
    add_subdirectory(src/api)
endif()
add_subdirectory(src/ui)
add_subdirectory(apps)
# Android app shell (Qt Quick frontend + JNI lifecycle glue).
if(ANDROID AND DSD_ENABLE_QT_UI)
    add_subdirectory(android)
endif()
# Unit tests are built when BUILD_TESTING is enabled.
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
