add_library(dsd-neo_core STATIC)

target_compile_definitions(
    dsd-neo_core
    PUBLIC DSD_NEO_EVENT_HISTORY_TRANSACTIONS
)

target_sources(
    dsd-neo_core
    PRIVATE
        audio/audio_activity.c
        audio/audio_sink.c
        audio/dmr_mix_media.c
        audio/dsd_audio.c
        audio/dsd_audio_input_switch.c
        audio/dsd_audio2.c
        audio/dispatch.c
        audio/dsd_audio_gate.c
        audio/voice_crypto.c
        audio/voice_level.c
        audio/gain.c
        audio/mix.c
        audio/p25p2_playout.c
        audio/convert.c
        audio/dsd_upsample.c
        vocoder/keyring.c
        vocoder/keyring_dmr_tg_map.c
        vocoder/dsd_mbe.c
        vocoder/dsd_mbe_purge.c
        frames/dsd_frame.c
        frames/dsd_dibit.c
        frames/dsd_dibit_reliability.c
        time/dsd_time.c
        time/dsd_time_state.c
        util/dsd_misc.c
        util/bit_packing.c
        util/dsd_init.c
        util/dsd_state_trunk_lcn.c
        util/dsd_state_lcn_nav.c
        util/channel_modes_rigctl.c
        util/dsd_state_p25_bandplan.c
        util/key_set.c
        util/scan_profile.c
        util/channel_label.c
        util/access_code.c
        util/heard_talkgroup.c
        util/nxdn_session.c
        util/id_pattern.c
        util/json.c
        util/received_identity.c
        util/received_identity_site.c
        util/p25_patch_policy.c
        util/p25_patch_state.c
        util/receive.c
        util/enc_lockout.c
        util/dsd_events.c
        util/dsd_event_staging.c
        util/call_state.c
        util/edacs_afs.c
        util/alias_learn.c
        util/dsd_alias.c
        util/p25_l3h_alias_talker.c
        util/talkgroup_policy.c
        util/source_alias.c
        util/unit_activity.c
        util/unit_activity_reason.c
        util/synctype.c
        file/dsd_file.c
        file/mbe_playlist.c
        file/managed_file.c
        file/managed_share.c
        file/wav_journal.c
        file/wav_recording.c
        file/wav_segment.c
        file/dsd_import.c
        file/p25_bandplan_csv.c
        file/source_alias_csv.c
        file/dmr_chan_overrides_csv.c
        file/p25_sm_log.c
        file/staged_text.c
        file/staged_text_activate.c
        gps/dsd_gps.c
        gps/nmea_sentence.c
        gps/p25_live_position.c
        gps/position_attribution.c
        gps/position_feed.c
)

# The two-level reliability rejects NaN and infinite symbols, which fast-math would
# fold away. It runs per voice symbol, so keep math-errno off as well: lrintf()
# then stays an inline conversion, and the arithmetic compiles as it does under
# fast-math.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        frames/dsd_dibit_reliability.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-fno-math-errno"
    )
elseif(MSVC)
    set_source_files_properties(
        frames/dsd_dibit_reliability.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

# The JSON writer turns a NaN or infinite telemetry value into null, and the
# parser refuses a number that overflows to infinity. These checks must survive
# the release presets' fast-math. Neither is on a per-sample path.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        util/json.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        util/json.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()

target_include_directories(
    dsd-neo_core
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${PROJECT_SOURCE_DIR}/src/core ${_PUBLIC_INCLUDES}
)

target_link_libraries(
    dsd-neo_core
    PUBLIC
        dsd-neo_runtime
        dsd-neo_dsp
        dsd-neo_fec
        dsd-neo_crypto
        dsd-neo_feature_radio
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
        dsd-neo_feature_pvc
        ${MBE_LINK_TARGET}
        ${LIBSNDFILE_LIBRARIES}
)

target_link_libraries(dsd-neo_core PRIVATE dsd-neo_warnings dsd-neo_feature_lz)
