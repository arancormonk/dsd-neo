# DSP module library
add_library(dsd-neo_dsp STATIC)

target_sources(
    dsd-neo_dsp
    PRIVATE
        demod_pipeline.cpp
        snr_bias.cpp
        snr_estimator.cpp
        costas.cpp
        resampler.cpp
        halfband.cpp
        mmse_interp.cpp
        ted.cpp
        fsk_modem.c
        firdes.cpp
        simd_widen.cpp
        simd_stats.cpp
        simd_fir.cpp
        dsd_filters.c
        pcm_input_staging.c
        rate_converter.c
        iq_resampler.c
        real_if.c
        live_iq_step.c
        analog_sink.c
        symbol_levels.c
        dsd_symbol.c
        frame_sync_level.c
        dsd_frame_sync.c
        frame_sync_ysf_word.c
        frame_sync_m17_eot.c
        frame_sync_profile.c
        frame_sync_p25_sync_context.c
        frame_sync_p25p1_anchor.c
        frame_sync_p25p2_anchor.c
        frame_sync_p25p1_compare.c
        frame_sync_unflushed.c
        unflushed_retune.c
        frame_sync_watchdog_tick.c
        frame_sync_policy.c
        frame_sync_dpmr.c
        sync_hamming.c
        dmr_sync.c
        sync_calibration.c
        symbol_anchor.c
        tetra_uplink_timing.c
        symbol_timing_debug.c
        analog_rx.c
        analog_ctcss.c
        analog_dcs.c
        analog_tone_policy.c
        analog_voice.c
        analog_audio.c
        speech_agc.c
        squelch_floor.c
        noise_squelch_bank.c
        nfm_noise_squelch.c
        squelch_step_model.c
        squelch_reader_model.c
        squelch_cascade_noise.c
        pcm_noise_squelch.c
)

set(_dsd_neo_dsp_target_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _dsd_neo_osx_arch_count)
    if(_dsd_neo_osx_arch_count EQUAL 1)
        list(GET CMAKE_OSX_ARCHITECTURES 0 _dsd_neo_dsp_target_arch)
    endif()
endif()

# x86-64 SIMD sources with arch-specific flags
if(_dsd_neo_dsp_target_arch MATCHES "x86_64|AMD64|amd64")
    target_sources(dsd-neo_dsp PRIVATE simd_fir_sse2.cpp)
    target_sources(dsd-neo_dsp PRIVATE simd_widen_sse2.cpp simd_stats_sse2.cpp)
    # Explicit SSE2 flag for clarity and cross-compilation safety
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(
            simd_fir_sse2.cpp
            PROPERTIES COMPILE_FLAGS "-msse2"
        )
        set_source_files_properties(
            simd_widen_sse2.cpp
            simd_stats_sse2.cpp
            PROPERTIES COMPILE_FLAGS "-msse2"
        )
    endif()

    # AVX2+FMA needs explicit flag; add source only if the compiler accepts it
    include(CheckCXXCompilerFlag)
    set(_avx2_flags "")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        check_cxx_compiler_flag("-mavx2 -mfma" DSD_NEO_HAS_AVX2_FLAGS)
        if(DSD_NEO_HAS_AVX2_FLAGS)
            set(_avx2_flags "-mavx2 -mfma")
        endif()
    elseif(MSVC)
        check_cxx_compiler_flag("/arch:AVX2" DSD_NEO_HAS_AVX2_MSVC)
        if(DSD_NEO_HAS_AVX2_MSVC)
            if(DSD_NATIVE_ARCH_FLAGS MATCHES "^/arch:")
                # Release-like configs already carry the host's /arch: level
                # (cmake/NativeArch.cmake); a second /arch: would override it
                # (D9025). MSVC compiles AVX2 intrinsics under any /arch:, and
                # the dispatcher runs them only on AVX2 hosts.
                set(_avx2_flags
                    "$<$<NOT:${DSD_NATIVE_ARCH_CONFIGS}>:/arch:AVX2>"
                )
            else()
                set(_avx2_flags "/arch:AVX2")
            endif()
        endif()
    endif()
    if(_avx2_flags)
        target_sources(dsd-neo_dsp PRIVATE simd_fir_avx2.cpp)
        target_sources(
            dsd-neo_dsp
            PRIVATE simd_widen_avx2.cpp simd_stats_avx2.cpp
        )
        set_source_files_properties(
            simd_fir_avx2.cpp
            PROPERTIES COMPILE_FLAGS "${_avx2_flags}"
        )
        set_source_files_properties(
            simd_widen_avx2.cpp
            simd_stats_avx2.cpp
            PROPERTIES COMPILE_FLAGS "${_avx2_flags}"
        )
        target_compile_definitions(
            dsd-neo_dsp
            PRIVATE $<$<COMPILE_LANGUAGE:CXX>:DSD_NEO_DSP_HAVE_AVX2_IMPL=1>
        )
    endif()
endif()

# ARM64 NEON (always available on AArch64)
if(_dsd_neo_dsp_target_arch MATCHES "aarch64|arm64|ARM64")
    target_sources(dsd-neo_dsp PRIVATE simd_fir_neon.cpp)
    target_sources(dsd-neo_dsp PRIVATE simd_widen_neon.cpp simd_stats_neon.cpp)
endif()

# Discriminator SNR k-means passes, private to snr_estimator.cpp. They keep the
# estimator's IEEE semantics: each sample's nearest center must match the scalar
# comparison exactly, and the double sums must not be reassociated further.
set(_dsd_neo_kmeans_sources simd_kmeans.cpp)
if(_dsd_neo_dsp_target_arch MATCHES "x86_64|AMD64|amd64")
    list(APPEND _dsd_neo_kmeans_sources simd_kmeans_sse2.cpp)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(
            simd_kmeans_sse2.cpp
            PROPERTIES COMPILE_FLAGS "-msse2"
        )
    endif()
    if(_avx2_flags)
        list(APPEND _dsd_neo_kmeans_sources simd_kmeans_avx2.cpp)
        set_source_files_properties(
            simd_kmeans_avx2.cpp
            PROPERTIES COMPILE_FLAGS "${_avx2_flags}"
        )
    endif()
endif()
if(_dsd_neo_dsp_target_arch MATCHES "aarch64|arm64|ARM64")
    list(APPEND _dsd_neo_kmeans_sources simd_kmeans_neon.cpp)
endif()
target_sources(dsd-neo_dsp PRIVATE ${_dsd_neo_kmeans_sources})
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        ${_dsd_neo_kmeans_sources}
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        ${_dsd_neo_kmeans_sources}
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# Statistics preserve ordered scalar behavior for non-finite inputs and signed
# zeros. Keep these checks and double-precision reductions under global fast-math.
set(_dsd_neo_stats_sources
    simd_stats.cpp
    simd_stats_sse2.cpp
    simd_stats_avx2.cpp
    simd_stats_neon.cpp
)

# The SNR estimator drops NaN and infinite samples and rejects a non-finite bias.
# It runs for metrics updates (not the sample path), and measures no
# slower with IEEE semantics, so keep them even when global fast-math is on.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        snr_estimator.cpp
        ${_dsd_neo_stats_sources}
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        snr_estimator.cpp
        ${_dsd_neo_stats_sources}
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# The analog voice band-pass and AGC (issue #518) turn NaN and infinite samples
# into silence and keep them out of their filter and envelope state, which
# fast-math would fold away. They run a few multiply-adds per audio sample, so
# IEEE semantics cost nothing measurable. The auto squelch's floor tracker
# promises the same gate for the same samples however they are cut into blocks;
# fast-math could reassociate its running window sums across a vectorised loop,
# making them depend on where a block starts. The NFM noise squelch makes the
# same promise for its band-pass and window sums, on the band-pass bank it
# shares with the PCM noise squelch, which promises it for its learner too. The
# replay's I/Q resampler promises the same bits however a capture is cut into
# blocks, which a vectoriser's alignment peeling could otherwise break. The
# speech AGC makes the same promise for its frame sums and its autocorrelation,
# and drops non-finite samples before they reach them. The real IF converter
# promises the same bits however its frames are cut into calls or a seek starts,
# and checks its filter design on the float taps it ships.
set(_dsd_neo_dsp_ieee_c_sources
    rate_converter.c
    iq_resampler.c
    real_if.c
    analog_sink.c
    analog_voice.c
    analog_audio.c
    speech_agc.c
    squelch_floor.c
    noise_squelch_bank.c
    nfm_noise_squelch.c
    squelch_step_model.c
    squelch_reader_model.c
    squelch_cascade_noise.c
    pcm_noise_squelch.c
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        ${_dsd_neo_dsp_ieee_c_sources}
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-fno-math-errno"
    )
    # The speech AGC's output is meant to be the same bits on every compiler and
    # architecture with one libm: no fused multiply-adds, which Clang on arm64 and
    # GCC with FMA would otherwise form and round differently (MSVC's /fp:precise
    # does not contract).
    set_property(
        SOURCE speech_agc.c
        APPEND
        PROPERTY COMPILE_OPTIONS "-ffp-contract=off"
    )
elseif(MSVC)
    set_source_files_properties(
        ${_dsd_neo_dsp_ieee_c_sources}
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

target_include_directories(
    dsd-neo_dsp
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${_PUBLIC_INCLUDES}
)

target_link_libraries(
    dsd-neo_dsp
    PUBLIC dsd-neo_runtime dsd-neo_feature_radio dsd-neo_feature_rtlsdr
)

target_link_libraries(dsd-neo_dsp PRIVATE dsd-neo_warnings dsd-neo_feature_pvc)

if(BUILD_TESTING)
    # Test seams are compiled into a private archive so the shipped DSP archive
    # never exposes hook-only symbols or depends on a test preprocessor mode.
    get_target_property(_dsd_neo_dsp_private_sources dsd-neo_dsp SOURCES)
    add_library(dsd-neo_dsp_private_test_support STATIC)
    target_sources(
        dsd-neo_dsp_private_test_support
        PRIVATE ${_dsd_neo_dsp_private_sources}
    )
    target_include_directories(
        dsd-neo_dsp_private_test_support
        PUBLIC ${PROJECT_SOURCE_DIR}/include
        PRIVATE ${_PUBLIC_INCLUDES}
    )
    target_compile_definitions(
        dsd-neo_dsp_private_test_support
        PRIVATE DSD_NEO_TEST_HOOKS
    )
    if(_avx2_flags)
        target_compile_definitions(
            dsd-neo_dsp_private_test_support
            PRIVATE $<$<COMPILE_LANGUAGE:CXX>:DSD_NEO_DSP_HAVE_AVX2_IMPL=1>
        )
    endif()
    target_link_libraries(
        dsd-neo_dsp_private_test_support
        PUBLIC dsd-neo_runtime dsd-neo_feature_radio dsd-neo_feature_rtlsdr
        PRIVATE dsd-neo_warnings dsd-neo_feature_pvc
    )
endif()
