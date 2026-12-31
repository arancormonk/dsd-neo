// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The one rule for refreshing stored RadioReference files; see the header. Pure and compiled unconditionally, like the
 * generators it uses.
 */

#include "rr_internal.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* A file's recorded sites among the fetched ones. All empty when the record does not name each of its sites
   (dsd_rr_site_ids_complete()), which only a talkgroup list gets past. */
typedef struct {
    dsd_rr_site* found; /* copies in the recorded order, their frequencies still the caller's; free() */
    size_t found_count;
    size_t gone;   /* ids no listed site has */
    size_t shared; /* ids several listed sites have */
} rr_refresh_sites;

static int
rr_refresh_is_chan(const dsd_rr_provenance* record) {
    return strcmp(record->kind, "chan") == 0;
}

dsd_rr_refresh_outcome
dsd_rr_refresh_record_refusal(const dsd_rr_provenance* record) {
    if (record == NULL || record->sid <= 0) {
        return DSD_RR_REFRESH_NO_ORIGIN;
    }
    if (!rr_refresh_is_chan(record)) {
        return strcmp(record->kind, "group") == 0 ? DSD_RR_REFRESH_NONE : DSD_RR_REFRESH_NO_ORIGIN;
    }
    if (record->site_ids[0] == '\0') {
        return DSD_RR_REFRESH_NO_ORIGIN;
    }
    int* ids = NULL;
    size_t count = 0;
    const int complete = rr_site_ids_parse(record->site_ids, &ids, &count);
    free(ids);
    if (complete < 0) {
        return DSD_RR_REFRESH_NO_MEMORY;
    }
    return complete ? DSD_RR_REFRESH_NONE : DSD_RR_REFRESH_IDS_INCOMPLETE;
}

/* Sort one recorded id into @p out, by dsd_rr_site_id_count()'s rule. */
static void
rr_refresh_look_up(const dsd_rr_refresh_system* system, int id, rr_refresh_sites* out) {
    const size_t listed = dsd_rr_site_id_count(system->sites, system->site_count, id);
    if (listed == 0U) {
        out->gone++;
        return;
    }
    if (listed > 1U) {
        out->shared++;
        return;
    }
    for (size_t i = 0; i < system->site_count; i++) {
        if (system->sites[i].site_db_id == id) {
            out->found[out->found_count] = system->sites[i];
            out->found_count++;
            return;
        }
    }
}

/* 0, or -1 with too little memory. */
static int
rr_refresh_find_sites(const dsd_rr_refresh_system* system, const char* site_ids, rr_refresh_sites* out) {
    int* ids = NULL;
    size_t count = 0;
    const int complete = rr_site_ids_parse(site_ids, &ids, &count);
    if (complete <= 0) {
        return complete;
    }
    out->found = (dsd_rr_site*)rr_calloc(count, sizeof(*out->found));
    if (out->found == NULL) {
        free(ids);
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        rr_refresh_look_up(system, ids[i], out);
    }
    free(ids);
    return 0;
}

/* What a generator's answer means; @p none is the word for "nothing to write". */
static dsd_rr_refresh_outcome
rr_refresh_generated(int rc, const char* text, dsd_rr_refresh_outcome none) {
    if (rc == RR_GENERATE_NO_MEMORY) {
        return DSD_RR_REFRESH_NO_MEMORY;
    }
    if (rc != RR_GENERATE_OK) {
        return DSD_RR_REFRESH_NOT_MADE;
    }
    return text != NULL ? DSD_RR_REFRESH_DONE : none;
}

static dsd_rr_refresh_outcome
rr_refresh_chan(const dsd_rr_refresh_system* system, const rr_refresh_sites* sites, dsd_rr_refresh_result* result) {
    if (sites->shared > 0U) {
        return DSD_RR_REFRESH_SITE_SHARED;
    }
    if (sites->found_count == 0U) {
        return DSD_RR_REFRESH_SITES_GONE;
    }
    const int rc = rr_generate_chan_text(system->info->protocol, sites->found, sites->found_count, &result->text,
                                         &result->text_len, &result->warnings);
    return rr_refresh_generated(rc, result->text, DSD_RR_REFRESH_NONE_LISTED);
}

/* Whether @p policy is one of the three, so that the enum can hold it. */
static int
rr_refresh_policy_known(int policy) {
    return policy >= (int)DSD_RR_TG_KEEP_ENABLED && policy <= (int)DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
}

static dsd_rr_refresh_outcome
rr_refresh_group(const dsd_rr_refresh_system* system, dsd_rr_refresh_result* result) {
    if (system->talkgroup_count == 0U) {
        return DSD_RR_REFRESH_NONE_LISTED;
    }
    if (!rr_refresh_policy_known(result->policy)) {
        return DSD_RR_REFRESH_NOT_MADE;
    }
    const int rc = rr_generate_group_text(system->info->protocol, system->talkgroups, system->talkgroup_count,
                                          (dsd_rr_encrypted_tg_policy)result->policy, &result->text, &result->text_len,
                                          &result->warnings);
    return rr_refresh_generated(rc, result->text, DSD_RR_REFRESH_NO_USABLE_ID);
}

/* Whether @p record is of a talkgroup list for more than one site that is called by none of them: it stays that. */
static int
rr_refresh_is_for_all_sites(const dsd_rr_provenance* record) {
    return !rr_refresh_is_chan(record) && record->site_label[0] == '\0' && strchr(record->site_ids, ',') != NULL;
}

/* Bring the record of a file that has a new text up to date. The sites stay as they were recorded: one missing from
   this fetch could never come back otherwise. How the system is started stays too: the user may have chosen it. */
static void
rr_refresh_new_record(const dsd_rr_refresh_system* system, const rr_refresh_sites* sites,
                      dsd_rr_refresh_result* result) {
    dsd_rr_provenance* record = &result->record;
    record->imported_at = system->refreshed_at > 0 ? system->refreshed_at : 0;
    if (system->info->name[0] != '\0') {
        rr_copy_field(record->system_name, sizeof(record->system_name), system->info->name);
    }
    if (sites->found_count > 0U && sites->shared == 0U && !rr_refresh_is_for_all_sites(record)) {
        rr_site_label(&sites->found[0], sites->found_count, dsd_rr_protocol_is_conventional(system->info->protocol),
                      record->site_label, sizeof(record->site_label));
    }
    if (rr_refresh_policy_known(result->policy)) {
        record->partial_enc_as_de = (result->policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) ? 1 : 0;
    }
}

/* Why @p record cannot be refreshed from @p system, before anything of it is looked at. */
static dsd_rr_refresh_outcome
rr_refresh_refusal(const dsd_rr_refresh_system* system, const dsd_rr_provenance* record) {
    const dsd_rr_refresh_outcome refusal = dsd_rr_refresh_record_refusal(record);
    if (refusal != DSD_RR_REFRESH_NONE) {
        return refusal;
    }
    if (record->sid != system->sid) {
        return DSD_RR_REFRESH_OTHER_SYSTEM;
    }
    /* Every kind this program knows has a token. */
    return dsd_rr_protocol_token(system->info->protocol) != NULL ? DSD_RR_REFRESH_NONE : DSD_RR_REFRESH_SYSTEM_UNKNOWN;
}

/* One file; @p result is zeroed. */
static void
rr_refresh_one(const dsd_rr_refresh_system* system, const dsd_rr_refresh_file* file, dsd_rr_refresh_result* result) {
    result->policy = file->policy;
    if (file->record == NULL) {
        result->outcome = DSD_RR_REFRESH_NO_ORIGIN;
        return;
    }
    result->record = *file->record;
    if (file->policy == DSD_RR_TG_POLICY_LEGACY) {
        result->policy = result->record.partial_enc_as_de ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL;
    }
    result->outcome = rr_refresh_refusal(system, &result->record);
    if (result->outcome != DSD_RR_REFRESH_NONE) {
        return;
    }
    rr_refresh_sites sites = {NULL, 0U, 0U, 0U};
    if (rr_refresh_find_sites(system, result->record.site_ids, &sites) != 0) {
        result->outcome = DSD_RR_REFRESH_NO_MEMORY;
        return;
    }
    result->sites_gone = sites.gone;
    result->outcome = rr_refresh_is_chan(&result->record) ? rr_refresh_chan(system, &sites, result)
                                                          : rr_refresh_group(system, result);
    if (result->outcome == DSD_RR_REFRESH_DONE) {
        rr_refresh_new_record(system, &sites, result);
    }
    free(sites.found);
}

static int
rr_refresh_args_ok(const dsd_rr_refresh_system* system, const dsd_rr_refresh_file* files) {
    if (system == NULL || files == NULL || system->info == NULL) {
        return 0;
    }
    if ((system->sites == NULL && system->site_count != 0U)
        || (system->talkgroups == NULL && system->talkgroup_count != 0U)) {
        return 0;
    }
    for (size_t i = 0; i < system->site_count; i++) {
        if (system->sites[i].freqs == NULL && system->sites[i].freq_count != 0U) {
            return 0;
        }
    }
    return 1;
}

int
dsd_rr_refresh_build(const dsd_rr_refresh_system* system, const dsd_rr_refresh_file* files, size_t count,
                     dsd_rr_refresh_result* results) {
    if (count == 0U) {
        return 0;
    }
    /* An array of more results than SIZE_MAX bytes hold cannot exist: @p count is wrong, and so nothing is written. */
    if (results == NULL || count > SIZE_MAX / sizeof(*results)) {
        return -1;
    }
    DSD_MEMSET(results, 0, count * sizeof(*results));
    if (!rr_refresh_args_ok(system, files)) {
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        rr_refresh_one(system, &files[i], &results[i]);
    }
    return 0;
}

void
dsd_rr_refresh_results_free(dsd_rr_refresh_result* results, size_t count) {
    for (size_t i = 0; results != NULL && i < count; i++) {
        free(results[i].text);
        dsd_rr_warning_list_free(&results[i].warnings);
        DSD_MEMSET(&results[i], 0, sizeof(results[i]));
    }
}
