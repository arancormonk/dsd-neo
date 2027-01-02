// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the RadioReference wizard saves when the files are shared, and its sentences. See rr_shared_wizard.h. */

#include "rr_shared_wizard.h"

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/app_control/library_pairs.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "rr_shared_library.h"
#include "ui_job.h"
#include "ui_text.h"

/* Bytes of the system's name in a sentence that has to fit two status rows of the menu, alone and with a reason. */
enum { NAME_BYTES = 28, SHORT_BYTES = 12, NAME_ROOM = 256 };

/* ---- An import ---- */

RrSharedImport*
rr_shared_import_new(void) {
    return (RrSharedImport*)calloc(1U, sizeof(RrSharedImport));
}

void
rr_shared_import_free(RrSharedImport* job) {
    if (job != NULL) {
        free(job->group_text);
        free(job->chan_text);
        if (job->session != NULL) {
            DSD_SECURE_ZERO(job->session, sizeof *job->session); /* the application key */
            free(job->session);
        }
        free(job);
    }
}

/* Gives what was put in to the session. */
static void
import_apply(RrSharedImport* job) {
    const dsd_app_library_pair_result* result = &job->result;
    job->payload.has_group = result->group_path[0] != '\0' ? 1U : 0U;
    job->payload.has_chan = result->chan_path[0] != '\0' ? 1U : 0U;
    (void)DSD_SNPRINTF(job->payload.group_path, sizeof job->payload.group_path, "%s", result->group_path);
    (void)DSD_SNPRINTF(job->payload.chan_path, sizeof job->payload.chan_path, "%s", result->chan_path);
    if (result->not_told) {
        job->held = DSD_APP_IMPORT_HOLD_REFUSED; /* without the marks nobody can say what the session would get */
        return;
    }
    dsd_app_import_use uses[2];
    size_t count = 0;
    if (job->payload.has_group) {
        const dsd_app_import_use use = {result->group_path, &result->group_seen};
        uses[count++] = use;
    }
    if (job->payload.has_chan) {
        const dsd_app_import_use use = {result->chan_path, &result->chan_seen};
        uses[count++] = use;
    }
    dsd_managed_command* hold = NULL;
    job->held = dsd_app_import_hold(uses, count, &hold);
    if (job->held != DSD_APP_IMPORT_HELD) {
        (void)DSD_SNPRINTF(job->refusal, sizeof job->refusal, "%s", dsd_managed_refusal());
        return;
    }
    ui_job_sends();
    job->applied = job->hooks.apply != NULL && job->hooks.apply(job->hook_user, &job->payload) > 0;
    dsd_app_import_hold_end(hold);
}

static void
import_run(void* user) {
    RrSharedImport* job = (RrSharedImport*)user;
    dsd_app_library_pair_result* result = &job->result;
    if (job->group_text != NULL || job->chan_text != NULL) {
        const dsd_app_library_pair pair = {.stem = job->stem,
                                           .may_replace = job->may_replace,
                                           .may_keep = job->may_keep,
                                           .keep_refusal = job->keep_refusal[0] != '\0' ? job->keep_refusal : NULL,
                                           .protocol = job->protocol,
                                           .group = {job->group_text, job->group_len, &job->group_record},
                                           .chan = {job->chan_text, job->chan_len, &job->chan_record}};
        dsd_app_library_pair_install(&pair, result);
    } else {
        DSD_MEMSET(result, 0, sizeof *result); /* DONE: there is nothing to save */
    }
    if (result->outcome == DSD_APP_LIBRARY_PAIR_DONE) {
        import_apply(job);
        const int changed = dsd_app_library_pair_save_system(
            result, &job->group_record, job->session, job->session_bias_tee, job->system_text, sizeof job->system_text);
        if (changed && job->held == DSD_APP_IMPORT_HOLD_CHANGED) {
            job->system_text[0] = '\0'; /* the session's answer says it */
        }
    }
}

static void
import_done(void* user) {
    RrSharedImport* job = (RrSharedImport*)user;
    job->answered = ui_job_was_answered();
    job->done(job->core, job);
    rr_shared_import_free(job);
}

static void
import_drop(void* user) {
    rr_shared_import_free((RrSharedImport*)user);
}

int
rr_shared_import_start(RrSharedImport* job) {
    static const UiJobKind kind = {import_run, import_done, import_drop};
    if (ui_job_start(&kind, job) != 0) {
        rr_shared_import_free(job);
        return -1;
    }
    return 0;
}

/* What is left of a change that failed, for the end of a sentence; "" when all is as it was. */
static void
left_text(const dsd_app_import_left* left, char* out, size_t out_sz) {
    out[0] = '\0';
    if (left->count > 0U) {
        (void)DSD_SNPRINTF(out, out_sz, " %s may be damaged. What was there is in imports/.staging/%s.",
                           ui_text_path_leaf(left->path), ui_text_path_leaf(left->kept));
    }
}

/* The files are in place, and the session did not get them: what the hold said. */
static void
not_held_text(const RrSharedImport* job, char* out, size_t out_sz) {
    char name[NAME_BYTES + 4];
    out[0] = '\0';
    if (job->held == DSD_APP_IMPORT_HOLD_CHANGED) {
        (void)DSD_SNPRINTF(out, out_sz, "%s changed meanwhile. Open the list again.",
                           rr_shared_short(job->name, NAME_BYTES, name, sizeof name));
    } else if (job->held == DSD_APP_IMPORT_HOLD_REFUSED) {
        const int why = job->refusal[0] != '\0';
        (void)DSD_SNPRINTF(out, out_sz, "The import was written but could not be applied to this session%s%s.",
                           why ? ": a file is " : "", job->refusal);
    }
}

void
rr_shared_import_error(const RrSharedImport* job, char* out, size_t out_sz) {
    static const char not_written[] = "The import files could not be written.";
    const dsd_app_library_pair_result* result = &job->result;
    char left[2 * NAME_ROOM + 128];
    switch (result->outcome) {
        case DSD_APP_LIBRARY_PAIR_DONE: not_held_text(job, out, out_sz); break;
        case DSD_APP_LIBRARY_PAIR_NOT_NOW: {
            const char* path = result->group_path[0] != '\0' ? result->group_path : result->chan_path;
            const int both = result->group_path[0] != '\0' && result->chan_path[0] != '\0';
            (void)DSD_SNPRINTF(out, out_sz, "%s %s%s is %s.", not_written,
                               path[0] != '\0' ? ui_text_path_leaf(path) : "The imports folder",
                               both ? " or its channel map" : "", result->refusal);
            break;
        }
        case DSD_APP_LIBRARY_PAIR_NO_IMPORTS:
            (void)DSD_SNPRINTF(out, out_sz, "The imports folder could not be read, so nothing was imported.");
            break;
        case DSD_APP_LIBRARY_PAIR_NO_LIBRARY:
            (void)DSD_SNPRINTF(out, out_sz, "The saved systems could not be read, so nothing was imported.");
            break;
        case DSD_APP_LIBRARY_PAIR_NO_NAME:
            (void)DSD_SNPRINTF(out, out_sz, "Every number for this name is taken. Delete an import of it first.");
            break;
        case DSD_APP_LIBRARY_PAIR_TOO_LONG:
            (void)DSD_SNPRINTF(out, out_sz, "%s The path of the imports folder is too long for their names.",
                               not_written);
            break;
        case DSD_APP_LIBRARY_PAIR_NOT_KEPT:
            (void)DSD_SNPRINTF(out, out_sz, "%s The earlier %s would stay, but could not be read: %s.", not_written,
                               job->group_text == NULL ? "talkgroup list" : "channel map", result->refusal);
            break;
        case DSD_APP_LIBRARY_PAIR_NO_MEMORY: (void)DSD_SNPRINTF(out, out_sz, "%s Out of memory.", not_written); break;
        default:
            left_text(&result->left, left, sizeof left);
            (void)DSD_SNPRINTF(out, out_sz, "%s%s", not_written, left);
            break;
    }
}

/* ---- A refresh ---- */

RrSharedRefresh*
rr_shared_refresh_new(void) {
    return (RrSharedRefresh*)calloc(1U, sizeof(RrSharedRefresh));
}

void
rr_shared_refresh_free(RrSharedRefresh* job) {
    if (job != NULL) {
        dsd_rr_refresh_results_free(job->results, 2U);
        free(job);
    }
}

static int
is_chan(const RrSharedRefresh* job, size_t i) {
    return strcmp(job->there[i].record.rr.kind, "chan") == 0;
}

/* Whether the record names the system, and what is missing for a channel map are the sites. */
static int
misses_sites(const dsd_rr_provenance* record) {
    return record->sid > 0 && strcmp(record->kind, "chan") == 0 && record->site_ids[0] == '\0';
}

/* Why the file of @p record cannot be refreshed, when none is. */
static const char*
stays_reason(dsd_rr_refresh_outcome outcome, const dsd_rr_provenance* record) {
    if (outcome == DSD_RR_REFRESH_NO_ORIGIN && misses_sites(record)) {
        return "This channel map does not record its sites. Import the system again to refresh it.";
    }
    switch (outcome) {
        case DSD_RR_REFRESH_NO_ORIGIN:
        case DSD_RR_REFRESH_OTHER_SYSTEM:
            return "This file does not record which system it came from. Import it again to refresh it.";
        case DSD_RR_REFRESH_IDS_INCOMPLETE:
            return "Its list of sites is not complete. Import the system again to refresh it.";
        case DSD_RR_REFRESH_SYSTEM_UNKNOWN:
            return "RadioReference does not say what kind of system this is any more, so it was not refreshed.";
        case DSD_RR_REFRESH_SITES_GONE: return "RadioReference no longer lists the site this file was built from.";
        case DSD_RR_REFRESH_SITE_SHARED:
            return "RadioReference now lists more than one site with this file's id, so it was not refreshed.";
        case DSD_RR_REFRESH_NONE_LISTED: return "RadioReference has no data for this file any more.";
        case DSD_RR_REFRESH_NO_USABLE_ID:
            return "None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored copy was "
                   "kept.";
        case DSD_RR_REFRESH_NO_MEMORY: return "Out of memory.";
        default: return "The refreshed data could not be turned into a file.";
    }
}

/* The same in few words, for a file that stays beside one that is new. */
static const char*
stays_beside_reason(dsd_rr_refresh_outcome outcome, const dsd_rr_provenance* record) {
    if (outcome == DSD_RR_REFRESH_NO_ORIGIN && misses_sites(record)) {
        return "its sites are not recorded.";
    }
    switch (outcome) {
        case DSD_RR_REFRESH_NONE_LISTED: return "there is no data for it.";
        case DSD_RR_REFRESH_SITES_GONE: return "its site is not listed.";
        case DSD_RR_REFRESH_SITE_SHARED: return "two sites have its id.";
        case DSD_RR_REFRESH_IDS_INCOMPLETE: return "its list of sites is not complete.";
        case DSD_RR_REFRESH_NO_USABLE_ID: return "no ID in it can be used.";
        case DSD_RR_REFRESH_NO_MEMORY: return "out of memory.";
        default: return "it could not be made.";
    }
}

/* Why none of the files is refreshed: once when there is one reason, and else for each. */
static void
all_stay_text(const RrSharedRefresh* job, const dsd_rr_refresh_outcome* outcomes, char* out, size_t out_sz) {
    const char* reasons[2] = {"", ""};
    for (size_t i = 0; i < job->count; i++) {
        reasons[i] = stays_reason(outcomes[i], &job->there[i].record.rr);
    }
    if (job->count < 2U || strcmp(reasons[0], reasons[1]) == 0) {
        (void)DSD_SNPRINTF(out, out_sz, "%s", reasons[0]);
        return;
    }
    const size_t chan = is_chan(job, 0U) ? 0U : 1U;
    (void)DSD_SNPRINTF(out, out_sz, "Talkgroup list: %s Channel map: %s", reasons[1U - chan], reasons[chan]);
}

int
rr_shared_refresh_allowed(const RrSharedRefresh* job, char* out, size_t out_sz) {
    dsd_rr_refresh_outcome refusals[2] = {DSD_RR_REFRESH_NO_ORIGIN, DSD_RR_REFRESH_NO_ORIGIN};
    for (size_t i = 0; i < job->count; i++) {
        refusals[i] = dsd_rr_refresh_record_refusal(&job->there[i].record.rr);
        if (refusals[i] == DSD_RR_REFRESH_NONE) {
            return 1;
        }
    }
    all_stay_text(job, refusals, out, out_sz);
    return 0;
}

size_t
rr_shared_refresh_build(RrSharedRefresh* job, const dsd_rr_refresh_system* system, char* out, size_t out_sz) {
    dsd_rr_refresh_file files[2];
    for (size_t i = 0; i < job->count; i++) {
        files[i].record = &job->there[i].record.rr;
        files[i].policy = job->there[i].record.policy;
    }
    dsd_rr_refresh_results_free(job->results, 2U);
    if (dsd_rr_refresh_build(system, files, job->count, job->results) != 0) {
        (void)DSD_SNPRINTF(out, out_sz, "%s", stays_reason(DSD_RR_REFRESH_NOT_MADE, &job->there[0].record.rr));
        return 0U;
    }
    size_t made = 0;
    dsd_rr_refresh_outcome outcomes[2] = {DSD_RR_REFRESH_NONE, DSD_RR_REFRESH_NONE};
    for (size_t i = 0; i < job->count; i++) {
        outcomes[i] = job->results[i].outcome;
        made += job->results[i].outcome == DSD_RR_REFRESH_DONE ? 1U : 0U;
    }
    if (made == 0U) {
        all_stay_text(job, outcomes, out, out_sz);
    }
    return made;
}

static void
refresh_run(void* user) {
    RrSharedRefresh* job = (RrSharedRefresh*)user;
    dsd_app_library_renewal files[2];
    size_t count = 0;
    for (size_t i = 0; i < job->count; i++) {
        const dsd_rr_refresh_result* made = &job->results[i];
        if (made->outcome == DSD_RR_REFRESH_DONE) {
            const dsd_app_library_renewal file = {&job->there[i], made->text, made->text_len, &made->record,
                                                  made->policy};
            files[count++] = file;
        }
    }
    dsd_app_library_pair_renew(files, count, &job->result);
    if (job->result.outcome != DSD_APP_LIBRARY_PAIR_DONE || job->hooks.post_import_path == NULL) {
        return;
    }
    /* The decoder's thread decides which of them it uses when it comes to the command. */
    job->pushed = 1;
    ui_job_sends();
    for (size_t i = 0; i < job->count; i++) {
        const int cmd = is_chan(job, i) ? DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD : DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD;
        if (job->results[i].outcome == DSD_RR_REFRESH_DONE
            && job->hooks.post_import_path(job->hook_user, cmd, job->there[i].path) <= 0) {
            job->pushed = 0;
        }
    }
}

static void
refresh_done(void* user) {
    RrSharedRefresh* job = (RrSharedRefresh*)user;
    for (size_t i = 0; i < job->count; i++) {
        job->stays |= job->results[i].outcome != DSD_RR_REFRESH_DONE;
    }
    job->answered = ui_job_was_answered();
    job->done(job->core, job);
    rr_shared_refresh_free(job);
}

static void
refresh_drop(void* user) {
    rr_shared_refresh_free((RrSharedRefresh*)user);
}

int
rr_shared_refresh_start(RrSharedRefresh* job) {
    static const UiJobKind kind = {refresh_run, refresh_done, refresh_drop};
    if (ui_job_start(&kind, job) != 0) {
        rr_shared_refresh_free(job);
        return -1;
    }
    return 0;
}

static void
refreshed_text(const RrSharedRefresh* job, char* out, size_t out_sz) {
    char name[NAME_ROOM];
    for (size_t i = 0; i < job->count; i++) {
        if (job->results[i].outcome != DSD_RR_REFRESH_DONE) {
            (void)DSD_SNPRINTF(out, out_sz, "Refreshed %s; its %s stays: %s",
                               rr_shared_short(job->name, SHORT_BYTES, name, sizeof name),
                               is_chan(job, i) ? "channel map" : "talkgroup list",
                               stays_beside_reason(job->results[i].outcome, &job->there[i].record.rr));
            return;
        }
    }
    (void)DSD_SNPRINTF(out, out_sz, job->pushed ? "Refreshed %s; the session reloads it if in use." : "Refreshed %s.",
                       rr_shared_short(job->name, NAME_BYTES, name, sizeof name));
}

int
rr_shared_refresh_text(const RrSharedRefresh* job, char* out, size_t out_sz) {
    const dsd_app_library_pair_result* result = &job->result;
    char left[2 * NAME_ROOM + 128];
    left_text(&result->left, left, sizeof left);
    switch (result->outcome) {
        case DSD_APP_LIBRARY_PAIR_DONE: refreshed_text(job, out, out_sz); return 1;
        case DSD_APP_LIBRARY_PAIR_NOT_NOW:
            (void)DSD_SNPRINTF(out, out_sz, "The file was left as it is: it is %s.", result->refusal);
            return 0;
        case DSD_APP_LIBRARY_PAIR_CHANGED:
            (void)DSD_SNPRINTF(out, out_sz, "The file changed while it was refreshing, so it was left as it is.%s",
                               left);
            return 0;
        case DSD_APP_LIBRARY_PAIR_UNUSABLE:
            (void)DSD_SNPRINTF(out, out_sz, "The refreshed file could not be read back, so the stored copy was kept.");
            return 0;
        default: (void)DSD_SNPRINTF(out, out_sz, "The refreshed file could not be written.%s", left); return 0;
    }
}

/* ---- The listening answer ---- */

dsd_rr_encrypted_tg_policy
rr_shared_next_policy(dsd_rr_encrypted_tg_policy policy) {
    return policy == DSD_RR_TG_KEEP_ENABLED   ? DSD_RR_TG_EXCLUDE_FULL
           : policy == DSD_RR_TG_EXCLUDE_FULL ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL
                                              : DSD_RR_TG_KEEP_ENABLED;
}
