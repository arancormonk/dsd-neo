// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the RadioReference wizard (rr_wizard_core.h) saves when the files are shared between programs: an import,
 * put in place and given to the session, and the new files of a refresh. Each is a job (ui_job.h) with all it needs.
 *
 * Curses-free. This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_WIZARD_H_
#define DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_WIZARD_H_

#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_pairs.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <stddef.h>

#include "rr_wizard_core.h"

/** An import: filled by the wizard, then the job's until @c done has it back. */
typedef struct RrSharedImport {
    char stem[192];
    char name[256]; /**< of the site, for the sentences */
    int may_replace;
    int may_keep;
    char keep_refusal[256]; /**< "" when the session takes a file that stays */
    dsd_rr_protocol protocol;
    char* group_text; /**< heap, NULL for none */
    size_t group_len;
    char* chan_text;
    size_t chan_len;
    dsd_import_record group_record;
    dsd_import_record chan_record;
    dsd_app_rr_apply_payload payload; /**< without the files */
    dsdneoUserConfig* session;        /**< heap: what the session runs on, as it would be saved; NULL when not known */
    int session_bias_tee;             /**< and whether its RTL-SDR has the bias tee on, which a config does not say */
    RrWizardHooks hooks;              /**< @c apply is called on the job's thread, once the files are held */
    void* hook_user;

    dsd_app_library_pair_result result; /**< DONE also when there was no file to write */
    dsd_app_import_hold_outcome held;   /**< of what was put in, before it was applied: only HELD is */
    char refusal[192];                  /**< of the hold, to follow "a file is" */
    int applied;                        /**< the session has the command */
    char system_text[256];              /**< what became of it as a saved system; "" when there is nothing to say */
    int answered;                       /**< for @c done: what the decoder said since is on the status line */

    RrWizardCore* core; /**< for @c done alone */
    void (*done)(RrWizardCore* core, const struct RrSharedImport* job);
} RrSharedImport;

/** @brief A zero-filled one, or NULL. */
RrSharedImport* rr_shared_import_new(void);
void rr_shared_import_free(RrSharedImport* job);

/** @brief Start it. @c done is called on the UI thread, and @p job freed after it. @return 0; -1 with @p job freed. */
int rr_shared_import_start(RrSharedImport* job);

/** @brief Why nothing was imported, or why what was is not applied; "" when the hold is HELD. Not for KEEP_REFUSED. */
void rr_shared_import_error(const RrSharedImport* job, char* out, size_t out_sz);

/** A refresh of the files of one row, from one fetch. */
typedef struct RrSharedRefresh {
    dsd_app_import_entry there[2]; /**< as they were listed, before anything is fetched */
    size_t count;
    char name[256]; /**< of the system, for the sentences */
    dsd_rr_refresh_result results[2];
    RrWizardHooks hooks; /**< @c post_import_path is called on the job's thread */
    void* hook_user;

    dsd_app_library_pair_result result;
    int pushed;   /**< the session was told of each new file */
    int answered; /**< as RrSharedImport::answered */
    int stays;    /**< for @c done: a file was not refreshed, which the decoder does not say */

    RrWizardCore* core;
    void (*done)(RrWizardCore* core, const struct RrSharedRefresh* job);
} RrSharedRefresh;

RrSharedRefresh* rr_shared_refresh_new(void);
void rr_shared_refresh_free(RrSharedRefresh* job);

/** @brief Whether a file of @p job can be refreshed, asked of the records alone, before a fetch; @p out says why not. */
int rr_shared_refresh_allowed(const RrSharedRefresh* job, char* out, size_t out_sz);

/** @brief Work out the new files from the fetched @p system.
 *
 * @return How many there are; 0 with the reason in @p out, of each file when they are not the same. */
size_t rr_shared_refresh_build(RrSharedRefresh* job, const dsd_rr_refresh_system* system, char* out, size_t out_sz);

/** @brief As rr_shared_import_start(). */
int rr_shared_refresh_start(RrSharedRefresh* job);

/** @brief What became of it. @return Whether the new files are in place. */
int rr_shared_refresh_text(const RrSharedRefresh* job, char* out, size_t out_sz);

/** @brief The next answer about encrypted talkgroups after @p policy: keep, block full, block full and partial. */
dsd_rr_encrypted_tg_policy rr_shared_next_policy(dsd_rr_encrypted_tg_policy policy);

#endif /* DSD_NEO_SRC_UI_TERMINAL_RR_SHARED_WIZARD_H_ */
