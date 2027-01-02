# The saved systems, scan lists, decryption profiles, settings and recording folders that the programs share, without
# Qt.
add_library(dsd-neo_library STATIC)

target_sources(
    dsd-neo_library
    PRIVATE
        backup_content.cpp
        backup_plan.cpp
        backup_reading.cpp
        library.cpp
        library_adding.cpp
        library_arrivals.cpp
        library_change.cpp
        library_commit.cpp
        library_editor.cpp
        library_files.cpp
        library_imports.cpp
        library_key_files.cpp
        library_left.cpp
        library_losses.cpp
        library_merge.cpp
        library_namings.cpp
        library_notices.cpp
        library_operations.cpp
        library_owners.cpp
        library_pair_system.cpp
        library_pairing.cpp
        library_pairs.cpp
        library_references.cpp
        library_removal.cpp
        library_said.cpp
        library_session.cpp
        library_replacing.cpp
        library_start.cpp
        library_systems.cpp
        library_terminal.cpp
        library_whole.cpp
        library_window.cpp
        receiver_shown.cpp
        record_compare.cpp
        recording_folder.cpp
        recording_tidy.cpp
        scan_plan.cpp
        scan_start.cpp
        setup_system.cpp
        start_list.cpp
        start_plan.cpp
        stored_json.cpp
        stored_profile.cpp
        stored_scan_list.cpp
        stored_settings.cpp
        stored_system.cpp
        terminal_systems.cpp
        told_apart.cpp
        window_index.cpp
        window_lists.cpp
)

target_include_directories(dsd-neo_library PUBLIC ${PROJECT_SOURCE_DIR}/include)

target_link_libraries(
    dsd-neo_library
    PUBLIC dsd-neo_session_plan
    # dsd-neo_app_control has the change of the imports, what a channel map or a target list names, as the engine's reader
    # says, and the rule of the recordings' storage limit. It never links this library back.
    PRIVATE dsd-neo_app_control dsd-neo_core dsd-neo_platform dsd-neo_warnings
)

# A stored number that is infinite or too small to tell from zero is none: IEEE semantics even when the global fast-math
# option is on.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(dsd-neo_library PRIVATE -fno-fast-math)
elseif(MSVC)
    target_compile_options(dsd-neo_library PRIVATE /fp:precise)
endif()

if(BUILD_TESTING)
    # The files that have test hooks at the steps of a start, with them: for whole programs, which link this beside the
    # library (tests/gui/first_start_hand.cpp). Here, as the tests' folder compiles these files with functions of its own.
    add_library(
        dsd-neo_library_steps
        OBJECT
        EXCLUDE_FROM_ALL
        library_files.cpp
        library_start.cpp
        library_whole.cpp
    )
    target_compile_definitions(dsd-neo_library_steps PRIVATE DSD_NEO_TEST_HOOKS)
    target_link_libraries(
        dsd-neo_library_steps
        PRIVATE
            dsd-neo_session_plan
            dsd-neo_app_control
            dsd-neo_core
            dsd-neo_platform
            dsd-neo_warnings
    )
endif()
