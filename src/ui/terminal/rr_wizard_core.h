// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RadioReference import wizard: the curses-free state machine.
 *
 * This core owns the step sequence, the credentials, the RadioReference client
 * and the worker->UI result marshaling. It draws nothing and includes no
 * curses: the presenter supplies every widget through RrWizardHooks. Nothing
 * enforces that seam at build time - cmake/arch_rules.cmake bans curses only
 * OUTSIDE src/ui/terminal/ - so the headless UI_RR_WIZARD target, which
 * compiles rr_wizard_core.c directly and links no UI library, is the only
 * thing that will catch a curses include creeping in here.
 *
 * Threads: every function below runs on the UI thread. The only exception is
 * the client's completion callback, which runs on the RadioReference worker
 * and does nothing but park a result in a mutex-guarded ring;
 * rr_wizard_core_pump() drains that ring back on the UI thread.
 *
 * rr_wizard_core_pump() is driven by rr_panel_tick(), which ui_menu_tick()
 * reaches on the UI thread's input loop.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_RR_WIZARD_CORE_H_
#define DSD_NEO_SRC_UI_TERMINAL_RR_WIZARD_CORE_H_

#include <stddef.h>

/* rr_import_apply.h carries the two payload types the hook table names.
 * radioreference.h and radioreference_import.h are named directly by the
 * Stage 7 accessors below, so both are included outright - the "unused
 * include" note that stood here while the header only declared the lifecycle
 * no longer applies. */
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_import.h>

/** @brief Where the wizard is. */
typedef enum {
    RR_STEP_IDLE = 0,
    RR_STEP_CREDS_USERNAME,
    RR_STEP_CREDS_PASSWORD,
    RR_STEP_CREDS_APPKEY,
    RR_STEP_VERIFY_ACCOUNT,
    RR_STEP_SEARCH_MODE,
    RR_STEP_SEARCH_ZIP,
    RR_STEP_SEARCH_SID,
    RR_STEP_BROWSE_COUNTRY,
    RR_STEP_BROWSE_STATE,
    RR_STEP_BROWSE_COUNTY,
    RR_STEP_RESULTS,
    RR_STEP_LOADING_SYSTEM,
    RR_STEP_SYSTEM,
    RR_STEP_REFRESHING,
    RR_STEP_SAVING, /**< shared files are put in place on a job (ui_job.h): not to be cancelled */
    RR_STEP_ERROR
} RrWizardStep;

/**
 * @brief Everything the core asks of its presenter.
 *
 * Every member may be NULL; the core NULL-checks before each call. A hook is
 * free to complete synchronously - both curses widgets do so on their failure
 * paths, and an empty chooser answers -1 from inside open_chooser.
 *
 * The core never opens a PROMPT over a widget it already opened: that one
 * matters, because the curses prompt closes any live prompt first and the
 * close delivers a spurious cancel. A chooser is different - it replaces
 * rather than closing, so chooser-over-chooser is safe and the core does not
 * defer it. The one case the core cannot cover is a restart
 * (rr_wizard_core_begin_import()) while a widget is up; the presenter owns
 * closing its widgets when the step changes.
 */
typedef struct {
    void (*open_string)(void* user, const char* title, const char* prefill, size_t cap);
    void (*open_secret)(void* user, const char* title, size_t cap);
    void (*open_chooser)(void* user, const char* title, const char* const* items, int count);
    void (*panel_changed)(void* user);
    void (*status)(void* user, const char* text); /* NEVER credentials */
    /* With files that are shared between programs these two are called on a job's thread. */
    int (*apply)(void* user, const dsd_app_rr_apply_payload* payload);
    int (*post_import_path)(void* user, int cmd_id, const char* path);
    int (*account_changed)(void* user, const dsd_app_rr_account_payload* account);
    /* The session's published pair as the current frame holds it (NULL before the first publication): the session
       gate and the in-use file check read it. Never the decoder's live structs, and never a fresh acquire, which
       would refresh the frame's pair in place (issue #672, B9). */
    const dsd_opts* (*session_opts)(void* user);
    const dsd_state* (*session_state)(void* user);
} RrWizardHooks;

typedef struct RrWizardCore RrWizardCore;

/*
 * Every import path this core builds uses this separator, and so does the
 * refresh chooser in rr_panel.c. It lives here rather than in rr_wizard_core.c
 * so the two never disagree: a path joined with '/' whose sidecar is then
 * looked up under '\\' simply fails to open.
 */
#ifdef _WIN32
#define RR_PATH_SEP '\\'
#else
#define RR_PATH_SEP '/'
#endif

/**
 * @brief Create a wizard core and its RadioReference client.
 *
 * The client is created eagerly rather than on first use, so a test can install
 * a transport before any request goes out.
 *
 * @param hooks     Copied by value; may have NULL members.
 * @param hook_user Opaque pointer handed back to every hook.
 * @return New core, or NULL on allocation or client-creation failure.
 */
RrWizardCore* rr_wizard_core_create(const RrWizardHooks* hooks, void* hook_user);

/**
 * @brief Cancel everything pending, join the worker and free the core.
 *
 * Safe on NULL. Can block for as long as dsd_rr_client_destroy() takes to join
 * its worker (documented up to ~1 s). Scrubs the credentials it held.
 */
void rr_wizard_core_destroy(RrWizardCore* w);

/** @brief Seed the username, typically from opts->rr_username. */
void rr_wizard_core_set_username(RrWizardCore* w, const char* username);

/** @brief Seed the password. Never persisted; scrubbed on destroy. */
void rr_wizard_core_set_password(RrWizardCore* w, const char* password);

/** @brief Seed the stored app-key override, typically from opts->rr_app_key. */
void rr_wizard_core_set_stored_app_key(RrWizardCore* w, const char* app_key);

/** @brief 1 when a password is held in memory, 0 otherwise. */
int rr_wizard_core_have_password(const RrWizardCore* w);

/**
 * @brief Start (or restart) an import, asking for whatever credential is missing.
 */
void rr_wizard_core_begin_import(RrWizardCore* w);

/* Widget events from the presenter. text == NULL / index == -1 mean cancel.
 * An empty string is NOT cancel (the prompt widget passes "" for Enter on an
 * empty field). Neither pointer is retained: the prompt frees its copy as soon
 * as the callback returns. */
void rr_wizard_core_on_prompt_done(RrWizardCore* w, const char* text);
void rr_wizard_core_on_chooser_done(RrWizardCore* w, int index);

/**
 * @brief Drain completed requests and advance the machine. UI thread only.
 * @return Non-zero when anything visible changed.
 */
int rr_wizard_core_pump(RrWizardCore* w);

/**
 * @brief Abandon the import: cancel every pending request and return to idle.
 *
 * Does not scrub the password - the core outlives one import and is torn down
 * only by rr_wizard_core_destroy().
 */
void rr_wizard_core_cancel(RrWizardCore* w);

/** @brief The current step. RR_STEP_IDLE for a NULL core. */
RrWizardStep rr_wizard_core_step(const RrWizardCore* w);

/** @brief 1 while at least one request is outstanding. */
int rr_wizard_core_fetch_in_flight(const RrWizardCore* w);

/** @brief Sanitized failure text; "" when there is none. Never a credential. */
const char* rr_wizard_core_error_text(const RrWizardCore* w);

/* --- Stage 7: system stage ------------------------------------------------ */

/** @brief The RadioReference system ID currently loaded/loading, or 0. */
int rr_wizard_core_sid(const RrWizardCore* w);

/** @brief Classification of the loaded system. NULL until RR_STEP_SYSTEM is reached. */
const dsd_rr_system_info* rr_wizard_core_system(const RrWizardCore* w);

/** @brief Sites of the loaded system. Never NULL for a live core; may hold count == 0. */
const dsd_rr_site_list* rr_wizard_core_sites(const RrWizardCore* w);

/** @brief Talkgroups of the loaded system, with dsd_rr_talkgroup::category resolved. Display only. */
const dsd_rr_talkgroup_list* rr_wizard_core_talkgroups(const RrWizardCore* w);

/** @brief 1 when site @p index is selected, 0 otherwise (0 for an out-of-range index). */
int rr_wizard_core_site_selected(const RrWizardCore* w, size_t index);

/** @brief How many sites are selected. */
size_t rr_wizard_core_selected_count(const RrWizardCore* w);

/** @brief Radio-select for a trunked system, multi-select for a conventional one. Rebuilds the plan. */
void rr_wizard_core_toggle_site(RrWizardCore* w, size_t index);

/** @brief which: 0 partial-enc (0/1), or the three answers about encrypted talkgroups with files that are shared
 * (dsd_rr_import_options::encrypted_tg_policy, LEGACY for everybody else),
 * 1 simulcast (-1/0/1), 2 esk (-1/0/1). Rebuilds the plan. */
void rr_wizard_core_cycle_option(RrWizardCore* w, int which);

/** @brief Current option answers. Never NULL for a live core. */
const dsd_rr_import_options* rr_wizard_core_options(const RrWizardCore* w);

/**
 * @brief The live import plan.
 *
 * INVALIDATED by every mutator: rr_wizard_core_toggle_site(),
 * rr_wizard_core_cycle_option(), rr_wizard_core_import_now(),
 * rr_wizard_core_cancel() and any pump that reloads a system all free the
 * previous plan first, and with it plan->group_csv_text, plan->chan_csv_text
 * and plan->warnings.items. Re-fetch this pointer at the top of every render;
 * never cache it, and never cache a warning string across a key event. NULL
 * before RR_STEP_SYSTEM.
 */
const dsd_rr_import_plan* rr_wizard_core_plan(const RrWizardCore* w);

/**
 * @brief Whether the plan's blocked_reason is the session's refusal
 *        (rr_wizard_core_apply_block_reason()) or too little memory rather than
 *        the planner's.
 *
 * Both can change under an unchanged plan (a trunk scan stops, the DSP bandwidth
 * is set), so a presenter hands Enter to rr_wizard_core_import_now() on such a
 * plan, which asks the session and builds the plan again, and refuses a
 * planner's block itself.
 */
int rr_wizard_core_session_blocked(const RrWizardCore* w);

/* --- Stage 8: committing the import --------------------------------------- */

/**
 * @brief Commit the previewed import. UI thread only.
 *
 * Writes "<stem> group.csv" and/or "<stem> chan.csv" plus one ".rr" sidecar
 * each into the imports directory, then asks the presenter to post
 * DSD_APP_CMD_RR_APPLY_IMPORT.
 *
 * The stem names the system AND the site, because one system is stored once per
 * site. It is resolved once for the pair: a path already owned by anything else
 * takes a " (2)", " (3)"... suffix, and running out of numbers is refused
 * outright rather than overwriting anything. A re-import of the same system AND
 * the same sites overwrites its own files in place, whatever their number, which
 * is what keeps a [trunking] group_in_file reference pointing at the refreshed
 * list.
 *
 * On success the core STAYS on RR_STEP_SYSTEM with its selection released, so
 * the next site of the same system is one keypress away rather than another
 * fetch. The plan is rebuilt, and with it invalidated - see
 * rr_wizard_core_plan().
 *
 * The files go in together (dsd_app_import_install()). When one cannot be
 * written, a previous import of the same site is left as it was, and nothing
 * is left where there was none. A file someone changed at that moment stays as
 * it is, beside what it replaced, and the error text names both. A rejected
 * apply is not such a failure: the new files are good and stay.
 *
 * A plan with no file to write (a TETRA system with no usable talkgroups)
 * resolves no imports folder and no stem; it is only applied.
 *
 * A half RadioReference has nothing usable for any more, which an earlier
 * import of the same site stored, stays in use: the session is asked about it
 * and gets it, its sidecar takes over how the system is started, and the status
 * line says so. Not for a conventional list, whose channel map is the list
 * itself. One that cannot stay in use keeps its name to itself: the import takes
 * another, or the browser would load both together.
 *
 * With files that are shared between programs (DSD_MANAGED_SHARED) all of that is one job (rr_shared_wizard.h), 0 says
 * that it began (RR_STEP_SAVING), and what came of it follows as said here. There only a pair whose two records name
 * these very sites is replaced, and no name is taken that the library has.
 *
 * @return 0 when every file landed AND the apply was accepted, -1 otherwise.
 *         On -1 the core is at RR_STEP_ERROR and rr_wizard_core_error_text()
 *         explains why - except when nothing is selected yet or the session
 *         refuses the import (rr_wizard_core_apply_block_reason()): the core
 *         then stays on RR_STEP_SYSTEM with the reason in the plan preview and
 *         the status line, and the loaded system is kept. A rejected apply does
 *         NOT unwind - the files stay on disk so the apply can be retried.
 */
int rr_wizard_core_import_now(RrWizardCore* w);

/**
 * @brief Final paths written by the last successful rr_wizard_core_import_now().
 *
 * "" when that half of the pair was neither written nor kept from an earlier
 * import of the same site. Valid until the next import.
 * Read by the tests and available to a presenter that wants to name the files
 * it just wrote; the Stage 11 refresh does NOT use them - it takes the path
 * from its own chooser.
 */
const char* rr_wizard_core_last_group_path(const RrWizardCore* w);
const char* rr_wizard_core_last_chan_path(const RrWizardCore* w);

/* --- Stage 11: refreshing a stored import --------------------------------- */

/**
 * @brief Re-fetch the system a stored CSV came from and rebuild that one file.
 *
 * The ".rr" sidecar beside @p csv_path is the only thing that makes a file
 * refreshable: it names the system, the site database ids the file was built
 * from and the partial-encryption answer that was given. A refresh matches
 * those stored ids against the freshly fetched site list, regenerates the one
 * CSV the sidecar names, validates the regenerated bytes in a staging file and
 * only then replaces the stored copy. It never re-tunes, never changes the
 * decode mode and never applies a full import; its only effect on a running
 * session is asking it to re-read the file, and only when the session is
 * already using that exact path.
 *
 * Missing credentials REFUSE rather than routing into the RR_STEP_CREDS_*
 * chain: the account is entered from the same RadioReference submenu the
 * refresh item lives in, so resuming across the ladder would buy a second
 * pending-operation state machine for no user-visible gain.
 *
 * On success the core returns to RR_STEP_IDLE and reports through the status
 * hook - a refresh is one shot, not a browsing session, and the presenter closes
 * the panel when the core goes idle. On failure it parks on RR_STEP_ERROR with
 * rr_wizard_core_error_text() explaining why.
 *
 * @param w        Core; the fetch runs asynchronously and completes in a later
 *                 rr_wizard_core_pump().
 * @param csv_path Absolute path of the stored CSV to refresh.
 * @param seen     What the file held when the user asked for the refresh
 *                 (dsd_app_import_identity_read()), or NULL to read it now. One
 *                 that could not be read then is refused, and a
 *                 file that holds anything else once the fetch is done is left
 *                 as it is. A caller that queues several files reads them all
 *                 at the start: a later one can be edited during the first's
 *                 fetch.
 * @return 0 when the fetch was started (the core is at RR_STEP_REFRESHING),
 *         -1 otherwise.
 */
int rr_wizard_core_begin_refresh(RrWizardCore* w, const char* csv_path, const dsd_app_import_identity* seen);

/**
 * @brief Refresh the files of one row of the shared imports from one fetch (radioreference_refresh.h).
 *
 * All that RadioReference still has something for go in together, or none does when one is not what the user saw. One
 * that cannot be made again stays, and the sentence says why.
 * @param there The files with their records and marks as they were listed; copied.
 * @param count 1 or 2, all of one system.
 * @param name  What to call them; copied.
 * @return As rr_wizard_core_begin_refresh().
 */
int rr_wizard_core_begin_shared_refresh(RrWizardCore* w, const dsd_app_import_entry* there, size_t count,
                                        const char* name);

/**
 * @brief Why this session refuses an RR apply of @p plan, if it does.
 *
 * DSD_APP_CMD_RR_APPLY_IMPORT's handler refuses an apply the session cannot
 * take, and that refusal can never reach the caller: dsd_app_drain_cmds()
 * discards the handler's return value and the submit call only reports whether
 * the command was QUEUED. Any path that posts an apply must pre-check with this,
 * or the user is told it worked and is then contradicted by a decoder-thread
 * toast. It asks dsd_app_rr_apply_block_reason() - the receiver verdict for the
 * plan's decode mode, a running trunk scan, and a trunk scan waiting for the
 * next start - over the published pair it is handed only; the live dsd_opts
 * belongs to the decoder thread. Core-free, so a presenter can call it before
 * it has one.
 *
 * @param osnap     The frame's published options; NULL (nothing published yet)
 *                  is no evidence against the import.
 * @param snap      The frame's published state; NULL skips the next-start rule.
 * @param plan      The plan the apply would carry; a plan still awaiting its
 *                  selection is checked for its decode mode and tuner owner.
 * @param has_group 1 when the apply loads a group list. The wizard passes what
 *                  its plan generated, before any file exists.
 * @param has_chan  1 when the apply loads a channel map.
 * @param out       Destination for the reason, as a sentence; written only when
 *                  blocked.
 * @param out_sz    Destination size.
 * @return 1 and fills @p out when blocked, 0 otherwise.
 */
int rr_wizard_core_apply_block_reason(const dsd_opts* osnap, const dsd_state* snap, const dsd_rr_import_plan* plan,
                                      int has_group, int has_chan, char* out, size_t out_sz);

/**
 * @brief Why this session refuses loading an import's files alone, if it does.
 *
 * The Imported Systems browser's "Load these files" leaves the decode mode and
 * the tuner owner alone, so only the checks that loading the files meets on the
 * decoder thread apply (dsd_app_rr_files_block_reason()), over the published
 * pair it is handed.
 *
 * @param osnap     The frame's published options; NULL passes.
 * @param snap      The frame's published state; NULL skips the next-start rule.
 * @param chan_path The channel map it loads, or NULL when there is none.
 * @param out       Destination for the reason, as a sentence; written only when
 *                  blocked.
 * @param out_sz    Destination size.
 * @return 1 and fills @p out when blocked, 0 otherwise.
 */
int rr_wizard_core_files_block_reason(const dsd_opts* osnap, const dsd_state* snap, const char* chan_path, char* out,
                                      size_t out_sz);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Install a mock transport, and suppress the dsd_rr_available() gate. */
void rr_wizard_core_set_transport_for_test(RrWizardCore* w, const dsd_rr_transport* t);

/** @brief Force the "result ring is full" condition the next pump must report. */
void rr_wizard_core_mark_ring_overflow_for_test(RrWizardCore* w);

/** @brief How many worker results this core has freed as stale (cancelled or superseded). */
int rr_wizard_core_stale_drops_for_test(const RrWizardCore* w);

/**
 * @brief Redirect the imports directory.
 *
 * While set, rr_wizard_core_import_now() uses @p dir verbatim and calls neither
 * dsd_user_imports_dir() nor dsd_user_imports_dir_create(). Pass NULL or "" to
 * clear.
 */
void rr_wizard_core_set_imports_dir_for_test(RrWizardCore* w, const char* dir);

/**
 * @brief Stage @p text beside @p path, validate it, and replace on success.
 * @return 0 ok, -1 the staging file could not be written, -2 it did not
 *         validate. The stored file is untouched in both failure cases.
 */
int rr_wizard_core_refresh_stage_replace_for_test(const char* path, const char* text, size_t len, int is_chan);

/**
 * @brief Turn stored site database ids into indexes into @p sites.
 * @return The number of indexes written into @p selected.
 */
size_t rr_wizard_core_refresh_match_sites_for_test(const dsd_rr_site_list* sites, const int* ids, size_t id_count,
                                                   size_t* selected, size_t selected_cap);

/**
 * @brief Compose the file stem an import writes its pair under.
 * @return Length written, excluding the terminator.
 */
size_t rr_wizard_core_stem_for_test(const char* system_name, const char* site_label, char* out, size_t out_sz);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_RR_WIZARD_CORE_H_ */
