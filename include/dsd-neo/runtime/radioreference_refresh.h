// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The one rule for refreshing stored RadioReference files from a fetched system.
 *
 * Pure: a fetched system and the records of the files go in; for each file a new text with its new record comes out,
 * or the reason why the file stays as it is. No network, no files and no clock. What a caller still does itself: read
 * the records before it fetches, check that each file and record is still what it read, check that a new text loads,
 * and put it in place.
 *
 * A caller that makes a record from something other than a .rr file (an index, say) also has to refuse first, before it
 * makes one, what a record cannot show:
 * - a row whose kind and type differ: the kind picks the text that replaces the file;
 * - a site list with a NUL in it: a C string ends there, and the sites after it would be lost without a word.
 *
 * The constraints of radioreference.h apply: every entry point is declared unconditionally, and nothing but <stddef.h>
 * and dsd-neo headers is included.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RADIOREFERENCE_REFRESH_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RADIOREFERENCE_REFRESH_H_H

#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** What became of one file. Everything but DSD_RR_REFRESH_DONE means that it stays, with its record. */
typedef enum {
    DSD_RR_REFRESH_NONE = 0,       /**< No answer: a zeroed result. */
    DSD_RR_REFRESH_DONE,           /**< There is a new text and a new record. */
    DSD_RR_REFRESH_NO_ORIGIN,      /**< The record is missing, names no system or no known kind, or is a channel map's
                                        and names no site. */
    DSD_RR_REFRESH_IDS_INCOMPLETE, /**< A channel map's record does not name each of its sites by an id of its own
                                        (dsd_rr_site_ids_complete()): the map would lose the others. */
    DSD_RR_REFRESH_OTHER_SYSTEM,   /**< The record names another system than the fetched one. */
    DSD_RR_REFRESH_SYSTEM_UNKNOWN, /**< The kind of the fetched system did not resolve: nothing of it is refreshed. */
    DSD_RR_REFRESH_SITES_GONE,     /**< RadioReference lists none of a channel map's sites any more. */
    DSD_RR_REFRESH_SITE_SHARED,    /**< RadioReference lists several sites with one of a channel map's ids. */
    DSD_RR_REFRESH_NONE_LISTED,    /**< RadioReference lists nothing for this file: no talkgroup at all, or no channel
                                        map can be made of the sites that are left (a single repeater needs none). */
    DSD_RR_REFRESH_NO_USABLE_ID,   /**< It lists talkgroups, but none with an ID that can be written. */
    DSD_RR_REFRESH_NOT_MADE, /**< The generator refused, or the listening policy of a talkgroup list is unknown. */
    DSD_RR_REFRESH_NO_MEMORY /**< Too little memory; nothing is known about what RadioReference lists. */
} dsd_rr_refresh_outcome;

/** A fetched system. All of it has arrived: a part that failed must not be handed in as one that lists nothing. */
typedef struct {
    int sid;                        /**< The system that was fetched. */
    const dsd_rr_system_info* info; /**< Only its name and its protocol are read. */
    const dsd_rr_site* sites;       /**< May be NULL when site_count is 0, as a site's freqs when it has none. */
    size_t site_count;
    const dsd_rr_talkgroup* talkgroups; /**< With their categories (dsd_rr_talkgroups_apply_categories()). May be NULL
                                             when talkgroup_count is 0. */
    size_t talkgroup_count;
    long long refreshed_at; /**< Unix seconds for the new records; 0 lets the writer of a record stamp it, and so
                                 does a value below 0. */
} dsd_rr_refresh_system;

/** One file to refresh. */
typedef struct {
    const dsd_rr_provenance* record; /**< What the caller read before it fetched; NULL when that failed. Must not lie
                                          in the results. */
    int policy; /**< The listening policy stored with the file, a dsd_rr_encrypted_tg_policy from 1 to 3, when more is
                     stored than the record's one bit; 0 (DSD_RR_TG_POLICY_LEGACY) when the bit is all there is. An int,
                     for it can come from a damaged or a newer store: any other value is unknown. */
} dsd_rr_refresh_file;

/** What became of one file: look at outcome first. Holds copies only, nothing of the caller's. */
typedef struct {
    char* text; /**< Heap, with a terminator; NULL unless DONE. */
    size_t text_len;
    size_t sites_gone; /**< Recorded sites RadioReference no longer lists; a new channel map is made without them. */
    /** The generator's: rows left out, names shortened. Also when the file stays. Best effort: one for which there was
     * no memory is missing, and nothing says so. */
    dsd_rr_warning_list warnings;
    /** DONE: the new record. Else the one handed in, unchanged; zeroed when there was none. */
    dsd_rr_provenance record;
    dsd_rr_refresh_outcome outcome;
    /** The policy that belongs to the record, 1 to 3: the bit alone reads as 2 or 3. An unknown one is given back as it
     * was, and so is 0 when there is no record. */
    int policy;
} dsd_rr_refresh_result;

/**
 * @brief Whether a record alone rules a refresh out, so that nothing needs to be fetched.
 *
 * dsd_rr_refresh_build() asks the same.
 *
 * @param record Record, or NULL for one that could not be read.
 * @return DSD_RR_REFRESH_NONE when nothing speaks against it; else NO_ORIGIN, IDS_INCOMPLETE or NO_MEMORY.
 */
dsd_rr_refresh_outcome dsd_rr_refresh_record_refusal(const dsd_rr_provenance* record);

/**
 * @brief Make the new texts and records of @p count files of one system.
 *
 * Each file is decided for itself: one that stays keeps no other back, and results[i] always answers files[i].
 *
 * - A talkgroup list comes from the system's talkgroups and the listening policy stored with it. It needs no site.
 * - A channel map is made from the recorded sites, looked up by id, in the recorded order. A site that is gone is left
 *   out and counted (sites_gone).
 * - A new record keeps its kind, system, sites (also those that are gone: they can come back) and how the system is
 *   started. It takes the system's name unless that is empty, the time, and a label for its sites when each of them is
 *   recorded, at least one is listed, and none shares its id; but a talkgroup list for more than one site that has no
 *   label gets none, for it belongs to all of them. Its one bit follows the policy.
 *
 * @param system  Fetched system.
 * @param files   Files, any number of either kind.
 * @param count   Number of files.
 * @param results Array of @p count results, none of which holds a record of @p files. Written over whatever it held, so
 *                results of an earlier call are freed first (dsd_rr_refresh_results_free()).
 * @return 0 when each file has its answer. -1 for invalid arguments, a site with a freq_count but no freqs among them,
 *         with every result zeroed; and for a @p count of results that no array can have, with nothing written.
 */
int dsd_rr_refresh_build(const dsd_rr_refresh_system* system, const dsd_rr_refresh_file* files, size_t count,
                         dsd_rr_refresh_result* results);

/** Free what @p count results hold and zero them. A caller that takes over a text sets it to NULL first. */
void dsd_rr_refresh_results_free(dsd_rr_refresh_result* results, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RADIOREFERENCE_REFRESH_H_H */
