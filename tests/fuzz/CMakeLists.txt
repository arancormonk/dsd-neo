function(dsd_neo_add_fuzzer target_name test_name source_file corpus_dir)
    set(output_corpus_dir "${CMAKE_CURRENT_BINARY_DIR}/corpus/${corpus_dir}")
    file(MAKE_DIRECTORY "${output_corpus_dir}")

    add_executable(${target_name} ${source_file})
    target_include_directories(
        ${target_name}
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/tests/test_support
            ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(
        ${target_name}
        PRIVATE dsd-neo_warnings dsd-neo_test_support ${ARGN}
    )
    target_compile_options(
        ${target_name}
        PRIVATE
            $<$<COMPILE_LANGUAGE:C>:-fsanitize=fuzzer-no-link>
            $<$<COMPILE_LANGUAGE:CXX>:-fsanitize=fuzzer-no-link>
    )
    target_link_options(${target_name} PRIVATE -fsanitize=fuzzer)
    add_test(
        NAME ${test_name}
        COMMAND
            ${target_name} -runs=100 -max_len=65536 -timeout=10
            -rss_limit_mb=2048 ${output_corpus_dir}
            ${CMAKE_CURRENT_SOURCE_DIR}/corpus/${corpus_dir}
    )
    set_tests_properties(${test_name} PROPERTIES LABELS fuzz)
endfunction()

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_runtime_config_user
  FUZZ_RUNTIME_CONFIG_USER
  fuzz_runtime_config_user.cpp
  runtime_config_user
  dsd-neo_runtime
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_runtime_freq_parse
  FUZZ_RUNTIME_FREQ_PARSE
  fuzz_runtime_freq_parse.c
  runtime_freq_parse
  dsd-neo_runtime
)

# The command-line checks that run before anything else (issue #1037): structure, then values, then the message.
dsd_neo_add_fuzzer(
  dsd-neo_fuzz_runtime_cli_argv
  FUZZ_RUNTIME_CLI_ARGV
  fuzz_runtime_cli_argv.c
  runtime_cli_argv
  dsd-neo_runtime
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_io_iq_metadata
  FUZZ_IO_IQ_METADATA
  fuzz_io_iq_metadata.c
  io_iq_metadata
  dsd-neo_io_iq
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_io_iq_wav
  FUZZ_IO_IQ_WAV
  fuzz_io_iq_wav.c
  io_iq_wav
  dsd-neo_io_iq
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_core_json_scan
  FUZZ_CORE_JSON_SCAN
  fuzz_core_json_scan.c
  core_json_scan
  dsd-neo_core
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_crypto_backup_header
  FUZZ_CRYPTO_BACKUP_HEADER
  fuzz_crypto_backup_header.c
  crypto_backup_header
  dsd-neo_crypto
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_core_csv_import
  FUZZ_CORE_CSV_IMPORT
  fuzz_core_csv_import.c
  core_csv_import
  dsd-neo_runtime
  dsd-neo_crypto
  dsd-neo_test_call_state_support
)
target_sources(
    dsd-neo_fuzz_core_csv_import
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src/core/file/dsd_import.c
        ${PROJECT_SOURCE_DIR}/src/core/file/p25_bandplan_csv.c
        # Source CSV parsing owns a candidate alias store before installing it.
        ${PROJECT_SOURCE_DIR}/src/core/file/source_alias_csv.c
        ${PROJECT_SOURCE_DIR}/src/core/util/source_alias.c
        # The DMR Tier III channel overrides file (--dmr-chan-overrides).
        ${PROJECT_SOURCE_DIR}/src/core/file/dmr_chan_overrides_csv.c
        ${PROJECT_SOURCE_DIR}/src/core/util/bit_packing.c
        # p25_bandplan_csv.c seeds the live IDEN tables through this.
        ${PROJECT_SOURCE_DIR}/src/core/util/dsd_state_p25_bandplan.c
        ${PROJECT_SOURCE_DIR}/src/core/util/enc_lockout.c
        # dsd_import.c owns the scan-list heap tail through these.
        ${PROJECT_SOURCE_DIR}/src/core/util/dsd_state_trunk_lcn.c
        # A channel-map row's key cells load through the key-set helpers.
        ${PROJECT_SOURCE_DIR}/src/core/util/key_set.c
        ${PROJECT_SOURCE_DIR}/src/core/util/nxdn_session.c
        ${PROJECT_SOURCE_DIR}/src/core/util/scan_profile.c
        ${PROJECT_SOURCE_DIR}/src/core/util/talkgroup_policy.c
        # talkgroup_policy.c takes the managed-file lock around its group file writes.
        ${PROJECT_SOURCE_DIR}/src/core/file/managed_file.c
        # Every CSV is put on the session's lease before it is opened.
        ${PROJECT_SOURCE_DIR}/src/core/file/managed_share.c
        ${PROJECT_SOURCE_DIR}/src/core/util/id_pattern.c
        # csvDmrTgKeyImport() clears the live map through keyring_dmr_tg_map_reset().
        ${PROJECT_SOURCE_DIR}/src/core/vocoder/keyring.c
        ${PROJECT_SOURCE_DIR}/src/core/vocoder/keyring_dmr_tg_map.c
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_protocol_m17_lsf
  FUZZ_PROTOCOL_M17_LSF
  fuzz_protocol_m17_lsf.c
  protocol_m17_lsf
  dsd-neo_proto_m17
)

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_protocol_p25p2_mac
  FUZZ_PROTOCOL_P25P2_MAC
  fuzz_protocol_p25p2_mac.c
  protocol_p25p2_mac
)
# Running the real VPDU path reaches core GPS decoding, which resolves utf8_to_text
# back in proto_dmr, so these archives are mutually dependent and need a link group.
if(NOT APPLE AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
    target_link_libraries(
        dsd-neo_fuzz_protocol_p25p2_mac
        PRIVATE
            "-Wl,--start-group"
            dsd-neo_test_p25_shims
            dsd-neo_proto_p25
            dsd-neo_proto_dmr
            dsd-neo_core
            "-Wl,--end-group"
    )
else()
    target_link_libraries(
        dsd-neo_fuzz_protocol_p25p2_mac
        PRIVATE
            dsd-neo_test_p25_shims
            dsd-neo_proto_p25
            dsd-neo_proto_dmr
            dsd-neo_core
    )
endif()

dsd_neo_add_fuzzer(
  dsd-neo_fuzz_protocol_dmr_block
  FUZZ_PROTOCOL_DMR_BLOCK
  fuzz_protocol_dmr_block.c
  protocol_dmr_block
  dsd-neo_proto_dmr
)

# Each fuzzer's temp folder (cmake/TestTmpdir.cmake).
include(TestTmpdir)
dsd_neo_add_test_tmpdirs()
