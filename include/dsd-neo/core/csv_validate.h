// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Dry-run CSV validation with row counts for UI feedback.
 *
 * Parses a CSV through the same loops as the real importers but into
 * throwaway state, so a frontend can report "N rows loaded, M skipped"
 * before wiring the file into a live session. Engine state is never touched.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_CSV_VALIDATE_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_CSV_VALIDATE_H_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_csv_validation {
    unsigned int accepted; /* data rows that would load */
    unsigned int skipped;  /* malformed or out-of-range data rows */
    unsigned int total;    /* data rows seen (header line excluded) */
} dsd_csv_validation;

/*
 * Each returns 0 when the file opened and was parsed (counts are valid, and
 * accepted may legitimately be 0), or -1 on open, read or allocation failure. A non-NULL out is zeroed on failure.
 */
/* Returns -1 on open, read or allocation failure; header and blank lines are excluded. */
int dsd_csv_validate_src_file(const char* path, dsd_csv_validation* out);
int dsd_csv_validate_group_file(const char* path, dsd_csv_validation* out);
int dsd_csv_validate_chan_file(const char* path, dsd_csv_validation* out);
/** Parse a mutable channel header with the importer's grammar. Returns the
 * keys_hex_csv, keys_dec_csv and options column indices (-1 when absent). */
int dsd_csv_channel_path_columns(char* header, int columns[3]);
/** Whether a channel ID reserves a positional slot in the canonical importer.
 * File-only key cells on a row without a slot are intentionally not loaded. */
int dsd_csv_channel_has_slot(const char* channel);

/** Nonsecret configured row scope. Inherited fields use -1; key_source is
 * 0 inherit, 1 direct, 2 collection, 3 explicitly empty. No key bytes or paths.
 * squelch_db is meaningful only with squelch_db_set (whole dB, 0 = off); -1 is a real
 * threshold there, so an inheriting row says so through squelch_db_set = 0. squelch_mode is the
 * row's own squelch's dsd_squelch_mode, and squelch_margin_db its dynamic margin in place of
 * squelch_db: --squelch auto[+N] (3..30 dB over the learned floor) or noise[+N] (3..30 dB of FM
 * quieting; issue #518 follow-up), 0 for a level. */
typedef struct {
    size_t index;
    uint64_t frequency_hz;
    char name[128];
    char mode[16];
    char profile_ref[64];
    int key_source;
    int force;
    int dmr_mapping_count;
    int squelch_db_set;
    int squelch_db;
    int squelch_mode;
    int squelch_margin_db;
    int bandwidth_hz; /* analog row's own channel width in Hz (an nfm row's --nfm-bandwidth-hz, an am row's
                         --am-bandwidth-hz); -1 inherits */
    /* An nfm row's own CTCSS/DCS tone policy (dsd_tone_filter_mode: OFF for --no-tone-filter, ALLOW, BLOCK); -1 when
       it runs the configured one. */
    int tone_filter;
    /* Its list as displayed (dsd_tone_set_format_display(): "100.0 Hz/D023N", the entries past the room counted); ""
       without one. */
    char tone_list[96];
    char receive_summary[256];
} dsd_csv_channel_profile;

typedef void (*dsd_csv_channel_profile_cb)(const dsd_csv_channel_profile* row, void* context);
/** Validate and inspect configured channel rows using temporary owned state.
 * Callbacks run synchronously only after parsing succeeds; row expires on return. */
int dsd_csv_inspect_channel_profiles(const char* path, void* context, dsd_csv_channel_profile_cb callback);
/** dsd_csv_inspect_channel_profiles(), each row's receive_summary noting the service names it leaves unreachable over
 * the configured policies @p baseline (dsd_scan_option_receive_summary_against(); NULL judges each row alone). */
struct dsd_scan_option_baseline;
int dsd_csv_inspect_channel_profiles_against(const char* path, const struct dsd_scan_option_baseline* baseline,
                                             void* context, dsd_csv_channel_profile_cb callback);
/** Dry runs of the -k / -K loaders: they report counts and never refuse a file for its rows. */
int dsd_csv_validate_key_file_dec(const char* path, dsd_csv_validation* out);
int dsd_csv_validate_key_file_hex(const char* path, dsd_csv_validation* out);
/** A -K (@p hex 1) or -k (@p hex 0) key file judged as the loaders take it: the dry run's counts in @p out, and -1 when
 * the loaders refuse the file (it is unreadable, or has data rows none of which loads), else 0. A header-only file is
 * admitted. Every frontend that admits a key file asks this. */
int dsd_csv_admit_key_file(const char* path, int hex, dsd_csv_validation* out);
/** Strict, atomic Vertex key to keystream validation. */
int dsd_csv_validate_vertex_file(const char* path, dsd_csv_validation* out);
int dsd_csv_validate_p25_bandplan_file(const char* path, dsd_csv_validation* out);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_CSV_VALIDATE_H_H */
