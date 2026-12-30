// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The two refresh rules of today; see the header. Written from the live code, step by step, not from the new rule. */

#include "rr_live_refresh_rules.h"

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

const char* const k_live_no_origin =
    "This file does not record which system it came from. Import it again to refresh it.";
const char* const k_live_ids_incomplete =
    "This channel map includes a site RadioReference gives no id, so it cannot be refreshed.";
const char* const k_live_too_many =
    "This channel map records more sites than a refresh can match, so it cannot be refreshed.";
const char* const k_live_gone = "RadioReference no longer lists the site this file was built from.";
const char* const k_live_shared =
    "RadioReference now lists more than one site with this file's id, so it was not refreshed.";
const char* const k_live_not_made = "The refreshed data could not be turned into a file.";
const char* const k_live_no_data = "RadioReference has no data for this file any more.";
const char* const k_live_no_id = "None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored "
                                 "copy was kept.";
const char* const k_live_unknown_kind =
    "RadioReference did not say what kind of system this is now, so the stored copy was kept.";

/* RR_REFRESH_MAX_SITE_IDS */
#define LIVE_TERMINAL_MAX_IDS 341U
/* More than a record's site_ids can hold. */
#define LIVE_MAX_IDS          1100U

/* The ids of @p text that parse, as rr_refresh_parse_site_ids() and site_ids_in() read them: a field of any length. */
static size_t
live_parse_ids(const char* text, int* out, size_t cap) {
    char fields[sizeof(((dsd_rr_provenance*)0)->site_ids)];
    size_t n = 0;
    (void)DSD_SNPRINTF(fields, sizeof fields, "%s", text);
    for (char* field = fields; field != NULL && n < cap;) {
        char* comma = strchr(field, ',');
        int value = 0;
        if (comma != NULL) {
            *comma = '\0';
        }
        if (dsd_parse_int_strict(field, 10, 1, INT_MAX, &value) == 0) {
            out[n] = value;
            n++;
        }
        field = (comma != NULL) ? comma + 1 : NULL;
    }
    return n;
}

/* The first listed site of each id, in the recorded order, and how many ids are listed more than once. */
static size_t
live_match(const dsd_rr_refresh_system* system, const int* ids, size_t id_count, size_t* selected, size_t* shared) {
    size_t n = 0;
    *shared = 0;
    for (size_t k = 0; k < id_count; k++) {
        *shared += (dsd_rr_site_id_count(system->sites, system->site_count, ids[k]) > 1U) ? 1U : 0U;
        for (size_t i = 0; i < system->site_count; i++) {
            if (system->sites[i].site_db_id == ids[k]) {
                selected[n] = i;
                n++;
                break;
            }
        }
    }
    return n;
}

const char*
live_terminal_refresh(const dsd_rr_refresh_system* system, const dsd_rr_provenance* record, char** text, size_t* len) {
    int ids[LIVE_TERMINAL_MAX_IDS];
    size_t selected[LIVE_TERMINAL_MAX_IDS];
    size_t recorded = 0;
    size_t shared = 0;
    const int is_chan = strcmp(record->kind, "chan") == 0;
    *text = NULL;
    *len = 0;
    if (record->sid <= 0 || (!is_chan && strcmp(record->kind, "group") != 0)) {
        return k_live_no_origin;
    }
    if (is_chan && record->site_ids[0] != '\0' && !dsd_rr_site_ids_complete(record->site_ids, &recorded)) {
        return k_live_ids_incomplete;
    }
    if (is_chan && recorded > LIVE_TERMINAL_MAX_IDS) {
        return k_live_too_many;
    }
    const size_t id_count = live_parse_ids(record->site_ids, ids, LIVE_TERMINAL_MAX_IDS);
    if (id_count == 0U) {
        return k_live_no_origin;
    }
    const size_t matched = live_match(system, ids, id_count, selected, &shared);
    if (matched == 0U) {
        return k_live_gone;
    }
    if (is_chan && shared > 0U) {
        return k_live_shared;
    }
    dsd_rr_import_options options = {-1, -1, record->partial_enc_as_de, DSD_RR_TG_POLICY_LEGACY};
    dsd_rr_import_plan plan;
    DSD_MEMSET(&plan, 0, sizeof plan);
    if (dsd_rr_import_plan_build(system->info, system->sites, system->site_count, selected, matched, system->talkgroups,
                                 system->talkgroup_count, &options, &plan)
        != 0) {
        return k_live_not_made;
    }
    char** half = is_chan ? &plan.chan_csv_text : &plan.group_csv_text;
    *text = *half;
    *len = is_chan ? plan.chan_csv_len : plan.group_csv_len;
    *half = NULL;
    dsd_rr_import_plan_free(&plan);
    if (*text != NULL) {
        return NULL;
    }
    return (!is_chan && system->talkgroup_count > 0U) ? k_live_no_id : k_live_no_data;
}

static const char*
live_window_group(const dsd_rr_refresh_system* system, int policy, char** text, size_t* len) {
    if (system->info->protocol == DSD_RR_PROTO_UNSUPPORTED) {
        return k_live_unknown_kind;
    }
    /* The generator refuses such a policy itself; the enum cannot hold one. */
    if (system->talkgroup_count > 0U
        && (policy < DSD_RR_TG_POLICY_LEGACY || policy > DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL)) {
        return k_live_not_made;
    }
    if (system->talkgroup_count > 0U
        && dsd_rr_generate_group_csv_with_policy(system->info->protocol, system->talkgroups, system->talkgroup_count,
                                                 (dsd_rr_encrypted_tg_policy)policy, text, len, NULL)
               != 0) {
        return k_live_not_made;
    }
    if (*text != NULL) {
        return NULL;
    }
    return system->talkgroup_count > 0U ? k_live_no_id : k_live_no_data;
}

const char*
live_window_refresh(const dsd_rr_refresh_system* system, const dsd_rr_provenance* record, int policy, char** text,
                    size_t* len) {
    static int ids[LIVE_MAX_IDS];
    static size_t selected[LIVE_MAX_IDS];
    size_t shared = 0;
    const int is_chan = strcmp(record->kind, "chan") == 0;
    *text = NULL;
    *len = 0;
    if (record->sid > 0 && is_chan && record->site_ids[0] != '\0'
        && !dsd_rr_site_ids_complete(record->site_ids, NULL)) {
        return k_live_ids_incomplete;
    }
    const size_t id_count = live_parse_ids(record->site_ids, ids, LIVE_MAX_IDS);
    if (record->sid <= 0 || (!is_chan && strcmp(record->kind, "group") != 0) || (is_chan && id_count == 0U)) {
        return k_live_no_origin;
    }
    if (!is_chan) {
        const int from_bit = record->partial_enc_as_de ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL;
        return live_window_group(system, policy == LIVE_NOT_STORED ? from_bit : policy, text, len);
    }
    const size_t matched = live_match(system, ids, id_count, selected, &shared);
    if (shared > 0U) {
        return k_live_shared;
    }
    if (matched == 0U) {
        return k_live_gone;
    }
    dsd_rr_site* chosen = (dsd_rr_site*)calloc(matched, sizeof *chosen);
    if (chosen == NULL) {
        return k_live_not_made;
    }
    for (size_t i = 0; i < matched; i++) {
        chosen[i] = system->sites[selected[i]];
    }
    const int rc = dsd_rr_generate_chan_csv(system->info->protocol, chosen, matched, text, len, NULL);
    free(chosen);
    if (rc != 0) {
        return k_live_not_made;
    }
    return *text != NULL ? NULL : k_live_no_data;
}
