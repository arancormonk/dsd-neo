# Platform abstraction library

add_library(dsd-neo_platform STATIC)

# Platform-specific sources
if(WIN32)
    target_sources(
        dsd-neo_platform
        PRIVATE
            threading_win32.c
            sockets_win32.c
            timing_win32.c
            file_compat_win32.c
            file_lock_win32.c
            private_dir_win32.c
            posix_compat_win32.c
    )
    target_link_libraries(dsd-neo_platform PUBLIC ws2_32 ole32 advapi32)
else()
    target_sources(
        dsd-neo_platform
        PRIVATE
            threading_posix.c
            sockets_posix.c
            timing_posix.c
            file_compat_posix.c
            file_identity_posix.c
            file_lock_posix.c
            private_dir_posix.c
            posix_compat_posix.c
    )
    # Every POSIX file builds with 64-bit file offsets (the top-level CMakeLists.txt). File identities also read a
    # recording dated past 2038 on a 32-bit glibc build: this one file takes 64-bit time as well. 32-bit glibc lays
    # struct stat out differently with it, so the file hands no struct stat, dsd_stat_t or time_t to any other file;
    # file_compat_posix.c and file_lock_posix.c check their descriptors through this file
    # (dsd_fd_regular_file_internal(), dsd_fd_is_at_path_internal()).
    set_source_files_properties(
        file_identity_posix.c
        PROPERTIES COMPILE_DEFINITIONS "_TIME_BITS=64"
    )
    find_package(Threads REQUIRED)
    target_link_libraries(dsd-neo_platform PUBLIC Threads::Threads)
endif()

if(ANDROID)
    # liblog carries __android_log_* for the runtime's platform log sink.
    target_link_libraries(dsd-neo_platform PUBLIC log)
endif()

# Platform-independent sources (compiled on all platforms including host tests)
target_sources(
    dsd-neo_platform
    PRIVATE
        audio_concealment.c
        c_numeric.cpp
        dir_tree.c
        env.c
        file_lock.c
        file_object.c
        input_backlog.c
        nonce.c
        pcm_stream.c
        write_frames.c
        ${PROJECT_SOURCE_DIR}/src/io/radio/tcp_quality_metrics.cpp
        ${PROJECT_SOURCE_DIR}/src/runtime/input_ring_watermark.cpp
)

# The "C"-locale number bridge (c_numeric.cpp) returns what strtod() read, NaN and
# infinity included, to readers that refuse them (config.cpp, the CLI value pass).
# Built with fast-math, an LTO build carries its "never NaN or infinite" result
# into those precise readers and folds their checks away (issue #1037).
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        c_numeric.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        c_numeric.cpp
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# Audio backend sources
if(DSD_AUDIO_BACKEND STREQUAL "portaudio")
    target_sources(dsd-neo_platform PRIVATE audio_portaudio.c)
    target_link_libraries(dsd-neo_platform PUBLIC PortAudio::PortAudio)
    target_include_directories(
        dsd-neo_platform
        PUBLIC ${PORTAUDIO_INCLUDE_DIRS}
    )
elseif(DSD_AUDIO_BACKEND STREQUAL "pulse")
    target_sources(
        dsd-neo_platform
        PRIVATE audio_pulse.c audio_pulse_playback.c audio_pulse_record.c
    )
    target_link_libraries(dsd-neo_platform PUBLIC ${PULSEAUDIO_LIBRARY})
    target_include_directories(
        dsd-neo_platform
        PUBLIC ${PULSEAUDIO_INCLUDE_DIRS}
    )
elseif(DSD_AUDIO_BACKEND STREQUAL "aaudio")
    target_sources(dsd-neo_platform PRIVATE audio_aaudio.c)
    target_link_libraries(dsd-neo_platform PUBLIC aaudio log)
else()
    target_sources(dsd-neo_platform PRIVATE audio_null.c)
endif()

target_include_directories(
    dsd-neo_platform
    PUBLIC ${PROJECT_SOURCE_DIR}/include
)

target_link_libraries(dsd-neo_platform PRIVATE dsd-neo_warnings)
