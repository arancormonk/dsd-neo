add_subdirectory(session)
add_subdirectory(library)

add_library(dsd-neo_app_control STATIC)

target_sources(
    dsd-neo_app_control
    PRIVATE
        actions/actions_audio.c
        actions/actions_logging.c
        actions/actions_radio.c
        actions/actions_signal_search.c
        signal_search_store.cpp
        actions/actions_trunk.c
        access_code_view.c
        site_identity_view.c
        site_identity_record.c
        analog_width_view.c
        app_command_queue.c
        command_files.c
        key_commands.c
        dmr_channel_commands.c
        call_view.c
        config_files.c
        crc_policy_view.c
        dmr_ras_view.c
        dmr_t3_view.c
        dmr_t3_view_copy.c
        dmr_t3_effective.c
        p25_network.c # WP-F2
        p25_metrics.c
        config_entries.cpp
        trunk_scan_validate.c
        trunk_scan_document.cpp
        frontend.c
        frontend_snr.c
        input_level_view.c
        input_view.c
        iq_capture_check.c # Issue #940
        import_change.c
        import_files.c
        import_hold.c
        import_list.c
        import_naming.c
        menu_services.c
        next_start_check.c
        notification_status.c
        radio_source_view.c
        rtl_device_view.c
        rigctl_connect.c
        rigctl_passband.c
        rr_apply_verdict.c
        rr_import_apply.c
        rtl_gain_view.c
        rx_tone_view.c
        receive_note.c
        receive_view.c
        recording_limit.cpp
        recording_view.c
        scan_avoid_view.c
        scan_entry_toast.c
        scan_list_results.c
        scan_list_rows.c
        scan_list_view.c
        scan_row_edit.c
        scan_row_view.c
        session_files.c
        scan_state_view.c
        scan_timing_view.c
        shown_action.c
        squelch_view.c
        symbol_profile.c
        tcp_audio_connect.c
        tetra_view.c
        unit_activity_view.c
        position_view.c
        telemetry_hooks_install.c
        telemetry_observers.c
        history_tap.c
        ui_history.c
        ui_opts_snapshot.c
        ui_snapshot.c
)

target_include_directories(
    dsd-neo_app_control
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${_PUBLIC_INCLUDES}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    dsd-neo_app_control
    PUBLIC
        dsd-neo_session_plan
        dsd-neo_core
        dsd-neo_runtime
        dsd-neo_feature_radio
        dsd-neo_feature_rtlsdr
)

target_link_libraries(
    dsd-neo_app_control
    PRIVATE
        dsd-neo_engine
        dsd-neo_io_audio
        dsd-neo_io_control
        dsd-neo_io_iq
        dsd-neo_io_radio
        dsd-neo_proto_dmr
        dsd-neo_proto_nxdn
        dsd-neo_proto_p25
        dsd-neo_proto_tetra
        dsd-neo_crypto
        dsd-neo_warnings
)

# The audio actions refuse a NaN, infinite or out-of-range GAIN_SET/AGAIN_SET
# value before it narrows to the float setting (<dsd-neo/core/gain_setting.h>);
# that check must survive the release presets' fast-math. It runs per command.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        actions/actions_audio.c
        PROPERTIES COMPILE_OPTIONS "-fno-fast-math"
    )
elseif(MSVC)
    set_source_files_properties(
        actions/actions_audio.c
        PROPERTIES COMPILE_OPTIONS "/fp:precise"
    )
endif()
