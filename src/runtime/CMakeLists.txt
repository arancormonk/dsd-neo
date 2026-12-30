# Runtime module library
add_library(dsd-neo_runtime STATIC)

target_sources(
    dsd-neo_runtime
    PRIVATE
        state_ext.c
        analog_channel.c
        input_dsp_rate.c
        wav_replay_fit.c
        config.cpp
        config_user.cpp
        config_user_loader.cpp
        config_user_validation.cpp
        config_retained_input.c
        config_load_guard.c
        config_schema.c
        decode_clock.c
        decode_mode.c
        tetra_rate.c
        fsk_bandwidth.c
        scan_mode.c
        signal_search.c
        signal_search_hooks.c
        signal_search_visit.c
        signal_search_avoids.c
        channel_scan_hooks.c
        stream_notice_hooks.c
        scan_options.c
        key_profile_ref.c
        scan_row_edit.c
        squelch.c
        squelch_analog_default.c
        rigctl_passband.c
        config_expand.c
        control_pump.c
        freq_parse.c
        analog_tones.c
        receive_policy.c
        input_spec.c
        spec_fields.c
        airspy_config.c
        input_level.c
        input_failure.c
        number_text.c
        path_policy.c
        user_data_dir.c
        frame_sync_hooks.c
        trunk_scan_hooks.c
        trunk_tuning_hooks.c
        trunk_cc_candidates.c
        rtl_stream_io_hooks.c
        rtl_stream_metrics_hooks.c
        m17_udp_hooks.c
        curl_common.c
        tile_fetch.c
        radioreference/rr_types.c
        radioreference/rr_soap.c
        radioreference/rr_client.c
        radioreference/rr_generate.c
        radioreference/rr_import.c
        radioreference/rr_provenance.c
        radioreference/rr_refresh.c
        rdio_export.c
        p25_optional_hooks.c
        rigctl_query_hooks.c
        telemetry_hooks.c
        udp_audio_hooks.c
        net_audio_input_hooks.c
        exitflag.c
        shutdown.c
        log.cpp
        mem.cpp
        ring.cpp
        input_ring.cpp
        fp_mode.c
        rt_sched.cpp
        unicode.cpp
        cli/args.c
        cli/argv_check.c
        cli/argv_values.c
        cli/compact.c
        cli/usage.c
        cli/oneshot_dmr_t3.c
        cli/tyt_bp_install.c
        bootstrap/bootstrap.c
        bootstrap/mbe_release.c
        bootstrap/system.c
        bootstrap/audio.c
        bootstrap/interactive.c
        ${CMAKE_CURRENT_BINARY_DIR}/version/git_ver.c
        ${CMAKE_CURRENT_BINARY_DIR}/radioreference/rr_app_key.c
)

# The decode clock's nanosecond-to-second conversions must stay correctly rounded
# divisions: fast-math turns `ns / 1e9` into a multiply by an inexact 1e-9, which
# puts every seconds stamp a rounding step off. A trunk tune's completion stamp is
# a decode-clock stamp compared with dsd_decode_now_mono_s(), so it converts the
# same way. Neither is on a per-sample path. The frequency parser refuses NaN and
# out-of-range values with ordered comparisons that fast-math folds away.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        decode_clock.c
        freq_parse.c
        trunk_tuning_hooks.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        decode_clock.c
        freq_parse.c
        trunk_tuning_hooks.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# The one-shot DMR Tier III calculator reads frequencies from a user file and
# must reject "+nan" and "+inf" before rounding them; it runs once per command.
# The argument parser refuses a NaN, infinite or out-of-range -g/-n gain before
# it narrows to the float setting (<dsd-neo/core/gain_setting.h>); it runs once.
# The value pass (cli/argv_values.c) refuses a NaN, infinite, subnormal or
# out-of-range number for every numeric option before anything runs (issue
# #1037); it runs once per command line.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        cli/args.c
        cli/argv_values.c
        cli/oneshot_dmr_t3.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        cli/args.c
        cli/argv_values.c
        cli/oneshot_dmr_t3.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# The SOAP parser uses NaN for missing coordinates and checks decimal overflow;
# config parsing/comparisons and input-level metrics also check nonfinite values.
# Preserve IEEE semantics even when the global fast-math option is enabled.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        input_level.c
        radioreference/rr_soap.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        input_level.c
        radioreference/rr_soap.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        config.cpp
        config_user.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        config.cpp
        config_user.cpp
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# Airspy input specs carry a squelch figure that must reject "nan"/"inf"; this is
# parsed once per input spec, never per sample. The squelch grammar (squelch.c) does
# the same for --squelch, every spec's sql field and a frontend's setting.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        airspy_config.c
        squelch.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        airspy_config.c
        squelch.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# Generate git version source within this target's build dir
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/version)
configure_file(
    ${PROJECT_SOURCE_DIR}/src/runtime/version/git_ver.c.in
    ${CMAKE_CURRENT_BINARY_DIR}/version/git_ver.c
    @ONLY
)

# Bake in the RadioReference application key, if this build was given one. The
# generated file lives only under build/, outside the ARCH_RULES glob root and
# outside what tools/format.sh touches, and must never be copied into src/.
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/radioreference)
configure_file(
    ${PROJECT_SOURCE_DIR}/src/runtime/radioreference/rr_app_key.c.in
    ${CMAKE_CURRENT_BINARY_DIR}/radioreference/rr_app_key.c
    @ONLY
)

target_include_directories(
    dsd-neo_runtime
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${_PUBLIC_INCLUDES}
)

target_compile_definitions(
    dsd-neo_runtime
    PRIVATE
        DSD_RUNTIME_HAS_TERMINAL_UI=$<BOOL:${DSD_ENABLE_TERMINAL_UI}>
        # The mbelib-neo release configure requires, for the start's check of
        # the library that was loaded (bootstrap/mbe_release.h).
        DSD_MBE_MIN_RELEASE="${_DSD_MBE_REQUIRED_VERSION}"
)

# Link platform abstraction library for threading primitives
target_link_libraries(
    dsd-neo_runtime
    PUBLIC
        dsd-neo_platform
        dsd-neo_feature_radio
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_colors_logs
        dsd-neo_feature_curl
        dsd-neo_feature_expat
)
target_link_libraries(dsd-neo_runtime PRIVATE dsd-neo_io_iq)
# The CLI value pass checks vendor keys with the crypto grammar (vendor_key_grammar.c, libc only).
target_link_libraries(dsd-neo_runtime PRIVATE dsd-neo_crypto)
if(WIN32)
    # shell32, ole32 and uuid: the user's data folder (user_data_dir.c)
    target_link_libraries(dsd-neo_runtime PRIVATE gdi32 shell32 ole32 uuid)
endif()

target_link_libraries(dsd-neo_runtime PRIVATE dsd-neo_warnings)
