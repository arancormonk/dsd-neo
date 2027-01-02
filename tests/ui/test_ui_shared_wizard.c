// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * UI_SHARED_WIZARD_*: the terminal's RadioReference wizard and "Refresh from RadioReference" when the files are shared
 * with the desktop window, driven by keys over the recorded answers of RadioReference: which names an import takes,
 * which files it replaces, that the session gets the files that were put in place, what a refresh changes and what it
 * leaves alone, and the three answers about encrypted talkgroups, while another real program changes or uses the files.
 * One case per run, named by the first argument.
 *
 * Two of its parts are the terminal beside the real window (UI_QT_SHARED_TOGETHER, both_programs_check.py).
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_pairs.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ui_prims.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csv_picker.h"
#include "managed_folder.h"
#include "managed_host.h"
#include "menu_prompts.h"
#include "rr_browse.h"
#include "rr_panel.h"
#include "rr_panel_format.h"
#include "rr_shared_wizard.h"
#include "rr_wizard_core.h"
#include "second_process.h"
#include "shared_imports_host.h"
#include "test_env.h"
#include "test_support.h"
#include "ui_job.h"
#include "ui_text.h"

/* ---- RadioReference, from its recorded answers ---- */

typedef struct {
    const char* method;
    const char* leaf;
    int of_system; /* the leaf goes on with the system */
} answer;

static const answer k_answers[] = {
    {"getUserData", "user_data", 0},
    {"getTrsType", "trs_types", 0},
    {"getTrsFlavor", "trs_flavors", 0},
    {"getTrsVoice", "trs_voices", 0},
    {"getTrsDetails", "trs_details_", 1},
    {"getTrsSites", "trs_sites_", 1},
    {"getTrsTalkgroups", "trs_talkgroups_", 1},
    {"getTrsTalkgroupCats", "trs_talkgroup_cats_p25", 0},
};

/* What it does otherwise: read on the client's thread, changed only while nothing is asked. */
static char* g_sites;                                              /* in place of the recorded sites */
static const char* g_talkgroups;                                   /* in place of the recorded talkgroups */
static atomic_int g_asked[sizeof k_answers / sizeof k_answers[0]]; /* how often for each */
static atomic_int g_gate;                                          /* the talkgroups wait while it is closed */
static atomic_int g_at_gate;

/* How often RadioReference was asked for @p method, or for anything (NULL). */
static int
asked_for(const char* method) {
    int count = 0;
    for (size_t i = 0; i < sizeof k_answers / sizeof k_answers[0]; i++) {
        count += method == NULL || strcmp(k_answers[i].method, method) == 0 ? atomic_load(&g_asked[i]) : 0;
    }
    return count;
}

/* Wait until @p flag is @p value. */
static void
await(atomic_int* flag, int value) {
    const uint64_t limit_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (atomic_load(flag) != value) {
        assert(dsd_realtime_mono_ms() < limit_ms);
        dsd_sleep_ms(1);
    }
}

/* A talkgroup without a usable ID alone. */
static const char k_no_talkgroups[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
    "<SOAP-ENV:Envelope xmlns:SOAP-ENV=\"http://schemas.xmlsoap.org/soap/envelope/\">"
    "<SOAP-ENV:Body><ns1:getTrsTalkgroupsResponse xmlns:ns1=\"http://api.radioreference.com/soap2\"><return>"
    "<item><tgDec>12x</tgDec><tgAlpha>Junk</tgAlpha></item>"
    "</return></ns1:getTrsTalkgroupsResponse></SOAP-ENV:Body></SOAP-ENV:Envelope>";

static char*
whole_text(const char* path) {
    enum { most = 2 * 1024 * 1024 };

    char* text = (char*)malloc((size_t)most + 1U);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    assert(text != NULL && fp != NULL);
    const size_t n = fread(text, 1U, (size_t)most, fp);
    assert(fclose(fp) == 0 && n < (size_t)most);
    text[n] = '\0';
    return text;
}

static char*
recorded(const char* leaf) {
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, DSD_NEO_TEST_RR_FIXTURE_DIR, leaf) == 0);
    return whole_text(path);
}

static char*
copy_of(const char* text) {
    const size_t size = strlen(text) + 1U;
    char* copy = (char*)malloc(size);
    assert(copy != NULL);
    DSD_MEMCPY(copy, text, size);
    return copy;
}

static int
perform(void* ctx, const dsd_rr_request* req, dsd_rr_response* resp) {
    (void)ctx;
    DSD_MEMSET(resp, 0, sizeof *resp);
    const char* method = strstr(req->body, "<ns1:");
    const char* system = strstr(req->body, ">220<") != NULL ? "edacs" : "p25";
    assert(method != NULL);
    method += strlen("<ns1:");
    for (size_t i = 0; i < sizeof k_answers / sizeof k_answers[0]; i++) {
        const size_t n = strlen(k_answers[i].method);
        if (strncmp(method, k_answers[i].method, n) != 0 || method[n] != '>') {
            continue;
        }
        const int talkgroups = strcmp(k_answers[i].method, "getTrsTalkgroups") == 0;
        const int sites = strcmp(k_answers[i].method, "getTrsSites") == 0;
        atomic_store(&g_asked[i], atomic_load(&g_asked[i]) + 1);
        if (talkgroups && atomic_load(&g_gate)) {
            atomic_store(&g_at_gate, 1);
            await(&g_gate, 0);
            atomic_store(&g_at_gate, 0);
        }
        if (talkgroups && g_talkgroups != NULL) {
            resp->body = copy_of(g_talkgroups);
        } else if (sites && g_sites != NULL) {
            resp->body = copy_of(g_sites);
        } else {
            char leaf[64];
            DSD_SNPRINTF(leaf, sizeof leaf, "%s%s.xml", k_answers[i].leaf, k_answers[i].of_system ? system : "");
            resp->body = recorded(leaf);
        }
        resp->body_len = strlen(resp->body);
        resp->http_status = 200;
        resp->status = DSD_RR_OK;
        return 0;
    }
    resp->status = DSD_RR_ERR_HTTP;
    return -1;
}

static const dsd_rr_transport k_transport = {.perform = perform};

/* The sites of the EDACS system without a channel number: then no channel map can be made. */
static void
list_no_channels(void) {
    g_sites = recorded("trs_sites_edacs.xml");
    int in_number = 0; /* between a "<lcn ...>" and the tag after it */
    for (char* c = g_sites; *c != '\0'; c++) {
        if (*c == '<') {
            in_number = strncmp(c, "<lcn", 4U) == 0 ? 1 : 0;
        } else if (*c == '>' && in_number == 1) {
            in_number = 2;
        } else if (in_number == 2) {
            *c = ' ';
        }
    }
}

/* One site of the P25 system with a name that no import can have as it is. */
static void
list_odd_name(void) {
    static const char name[] = "Johnson Co Simulcast";
    g_sites = recorded("trs_sites_p25.xml");
    char* at = strstr(g_sites, name);
    assert(at != NULL);
    at[strlen("Johnson")] = '~';
}

static void
list_all_again(void) {
    free(g_sites);
    g_sites = NULL;
    g_talkgroups = NULL;
}

/* ---- The user ---- */

static RrWizardCore* g_core;

static void
frame(void) {
    ui_job_tick();
    rr_panel_tick(g_opts, g_state);
    dsd_sleep_ms(1);
}

/* Frames until the wizard is at @p step and no job runs. */
static void
until(RrWizardStep step) {
    const uint64_t limit_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (rr_wizard_core_step(g_core) != step || ui_job_active()) {
        if (dsd_realtime_mono_ms() >= limit_ms) {
            DSD_FPRINTF(stderr, "still at step %d, not %d: \"%s\" \"%s\"\n", (int)rr_wizard_core_step(g_core),
                        (int)step, g_status, rr_wizard_core_error_text(g_core));
            assert(0);
        }
        frame();
    }
}

static void
type(const char* text) {
    assert(ui_prompt_active());
    for (const char* c = text; *c != '\0'; c++) {
        assert(ui_prompt_handle_key((unsigned char)*c) == 1);
    }
    assert(ui_prompt_handle_key('\n') == 1);
}

/* The account is there, so that nothing is asked for it. */
static void
sign_in(void) {
    DSD_SNPRINTF(g_opts->rr_username, sizeof g_opts->rr_username, "%s", "somebody");
    DSD_SNPRINTF(g_opts->rr_app_key, sizeof g_opts->rr_app_key, "%s", "key");
    rr_panel_tick(g_opts, g_state); /* the frame that has them */
    g_core = rr_panel_seeded_core();
    assert(g_core != NULL);
    rr_wizard_core_set_password(g_core, "word");
    rr_wizard_core_set_transport_for_test(g_core, &k_transport);
}

static void
begin(void) {
    make_library();
    terminal_begin();
    sign_in();
}

static void
end(void) {
    terminal_end();
    list_all_again();
}

/* The wizard on the sites of the system @p sid. */
static void
open_system(const char* sid) {
    rr_panel_open_import(g_opts, g_state);
    until(RR_STEP_SEARCH_MODE);
    pick(2);
    type(sid);
    until(RR_STEP_SYSTEM);
}

/* Enter on the sites, and what comes of it. */
static void
import_it(RrWizardStep then) {
    assert(rr_panel_handle_key('\n') == 1);
    until(then);
}

/* The same, but the decoder is done with the command before the next frame; the menu is open, whose frames follow it. */
static void
answer_slowly(void) {
    const uint64_t limit_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    const uint32_t before = g_state->ui_msg_seq;
    while (g_state->ui_msg_seq == before) {
        assert(dsd_realtime_mono_ms() < limit_ms);
        dsd_runtime_pump_controls(g_opts, g_state);
        dsd_sleep_ms(1);
    }
    keep_toast();
    while (ui_job_active()) {
        assert(dsd_realtime_mono_ms() < limit_ms);
        ui_menu_tick(g_opts, g_state);
        dsd_sleep_ms(1);
    }
}

static void
import_it_slowly(void) {
    dsd_runtime_pump_controls(g_opts, g_state); /* what was sent before that */
    ui_menu_tick(g_opts, g_state);
    assert(rr_panel_handle_key('\n') == 1);
    answer_slowly();
}

/* Frames until the files are being put in place. */
static void
until_saving(void) {
    const uint64_t limit_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (rr_wizard_core_step(g_core) != RR_STEP_SAVING) {
        assert(dsd_realtime_mono_ms() < limit_ms);
        rr_panel_tick(g_opts, g_state);
        dsd_sleep_ms(1);
    }
}

static void
leave_wizard(void) {
    rr_panel_close();
    ui_chooser_close();
    ui_prompt_close_all();
}

static void
expect_error(const char* want) {
    assert(rr_wizard_core_step(g_core) == RR_STEP_ERROR);
    expect_text(rr_wizard_core_error_text(g_core), want);
    leave_wizard();
}

/* The browser's Refresh for the system in row @p row. */
static void
start_refresh(int row) {
    rr_panel_open_library(g_opts, g_state);
    let_it_finish();
    pick(row);
    expect_text(ui_chooser_test_item(1), "Refresh from RadioReference");
    pick(1);
}

/* ---- The files ---- */

static dsd_import_record
record_of(const char* name) {
    static dsd_app_import_entry entry;
    assert(dsd_app_import_read(import_path(name), &entry) == DSD_APP_IMPORT_VALID);
    return entry.record;
}

/* The leaf of the @p n-th import, in the order of their paths, among those that end in @p ending; "" for none. */
static const char*
import_named(const char* ending, int n) {
    static char name[DSD_TEST_PATH_MAX];
    dsd_app_import_list list;
    name[0] = '\0';
    assert(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_READ);
    for (size_t i = 0; i < list.count; i++) {
        const char* leaf = ui_text_path_leaf(list.entries[i].path);
        const size_t len = strlen(leaf);
        if (len > strlen(ending) && strcmp(leaf + len - strlen(ending), ending) == 0 && n-- == 0) {
            DSD_SNPRINTF(name, sizeof name, "%s", leaf);
        }
    }
    dsd_app_import_list_free(&list);
    return name;
}

static size_t
imports(void) {
    dsd_app_import_list list;
    assert(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_READ);
    const size_t count = list.count;
    dsd_app_import_list_free(&list);
    return count;
}

/* Whether the import @p name has @p text. */
static int
has_text(const char* name, const char* text) {
    char* now = whole_text(import_path(name));
    const int same = strcmp(now, text) == 0;
    free(now);
    return same;
}

/* The file @p name of the import that was just made, kept by the caller. */
static char*
keep_text(const char* name) {
    return whole_text(import_path(name));
}

/* Give the record of @p name other keys, in a new file: @p policy, 0 to leave it, and sites unless NULL. */
static void
change_record(const char* name, int policy, const char* sites, const char* shown_name) {
    char text[DSD_IMPORT_RECORD_TEXT_MAX];
    char side[DSD_TEST_PATH_MAX + 4];
    dsd_import_record record = record_of(name);
    if (policy != 0) {
        record.policy = policy;
    }
    if (sites != NULL) {
        DSD_SNPRINTF(record.rr.site_ids, sizeof record.rr.site_ids, "%s", sites);
    }
    if (shown_name != NULL) {
        dsd_import_record_set_name(&record, shown_name);
    }
    record.rr.recipe.tune_hz = 851012500;
    record.rr.imported_at = 1700000000;
    assert(dsd_import_record_text(&record, text, sizeof text) == 0);
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(name));
    put_new(side, text);
}

/* The two names of the one pair that there is. */
static char g_group[DSD_TEST_PATH_MAX];
static char g_chan[DSD_TEST_PATH_MAX];

static void
note_pair(void) {
    DSD_SNPRINTF(g_group, sizeof g_group, "%s", import_named(" group.csv", 0));
    DSD_SNPRINTF(g_chan, sizeof g_chan, "%s", import_named(" chan.csv", 0));
    assert(g_group[0] != '\0' && g_chan[0] != '\0');
}

/* Imports the system @p sid and leaves the wizard. */
static void
import_first(const char* sid) {
    open_system(sid);
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    note_pair();
}

/* ---- An import ---- */

static void
may_make_library(void* user, dsd_app_lists_obstacle* obstacle) {
    (void)user;
    (void)obstacle;
}

static int
case_import(void) {
    begin();
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    expect_status("Imported Johnson Co Simulcast.");
    note_pair();
    assert(imports() == 2U);
    expect_text(g_group, "SARA Network - Johnson Co Simulcast group.csv");
    expect_text(g_chan, "SARA Network - Johnson Co Simulcast chan.csv");
    const dsd_import_record record = record_of(g_group);
    assert(record.rr.sid == 6673 && record.policy == 3 && record.rr.partial_enc_as_de == 1);
    expect_text(record.rr.site_ids, "16863");
    expect_text(record.rr.system_name, "SARA Network");
    assert(record.rr.recipe.present == 1 && record_of(g_chan).rr.recipe.tune_hz == record.rr.recipe.tune_hz);
    /* The session has them on its lease before it comes to the command, and uses these files. */
    char lease[2 * DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(lease, sizeof lease, "imports/%s|imports/%s|", g_group, g_chan);
    assert(lease_is(1, lease));
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path(g_group));
    expect_file(g_opts->chan_in_file, import_path(g_chan));
    /* The next site of the same system costs no fetch. */
    const int asked = asked_for(NULL);
    assert(asked_for("getTrsTalkgroups") == 1 && asked_for("getTrsSites") == 1 && asked_for("getTrsDetails") == 1);
    assert(rr_panel_handle_key(KEY_DOWN) == 1);
    assert(rr_panel_handle_key(' ') == 1);
    import_it(RR_STEP_SYSTEM);
    expect_status("Imported Linn Co Simulcast.");
    assert(imports() == 4U && asked_for(NULL) == asked);
    leave_wizard();
    end();
    return 0;
}

/* With a library of saved systems the import is one of them, which the panel says beside the decoder's message. */
static int
case_import_becomes_system(void) {
    begin();
    const dsd_app_library_request request = {
        .config_dir = g_dir, .program = "terminal program", .may_make = may_make_library};
    assert(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
    /* The session was started with an input, and runs on that. */
    DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", "rtltcp:192.0.2.20:1234");
    g_opts->rtl_gain_value = 30;
    g_opts->rtl_bias_tee = 1;
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    expect_status("Imported Johnson Co Simulcast.");
    expect_text(rr_wizard_core_plan(g_core)->blocked_reason,
                "Saved as \"SARA Network \xE2\x80\x94 Johnson Co Simulcast\". "
                "Select another site to import, or Esc to finish.");
    dsd_runtime_pump_controls(g_opts, g_state);
    char* saved = whole_text(in_dir("library" SEP "saved_systems.json"));
    assert(strstr(saved, "\"host\":\"192.0.2.20\"") != NULL && strstr(saved, "\"sourceType\":\"rtltcp\"") != NULL);
    assert(strstr(saved, "\"gainDb\":30") != NULL && strstr(saved, "\"biasTee\":1") != NULL);
    free(saved);
    leave_wizard();
    end();
    return 0;
}

/* A replay runs on no receiver, whatever the config names that it was started with: that is kept for who saves it. */
static int
case_import_in_replay_becomes_system(void) {
    begin();
    const dsd_app_library_request request = {
        .config_dir = g_dir, .program = "terminal program", .may_make = may_make_library};
    assert(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
    dsdneoUserConfig* const loaded = (dsdneoUserConfig*)calloc(1U, sizeof *loaded);
    assert(loaded != NULL);
    dsd_user_config_init(loaded);
    loaded->has_input = 1;
    loaded->input_source = DSDCFG_INPUT_RTLTCP;
    DSD_SNPRINTF(loaded->rtltcp_host, sizeof loaded->rtltcp_host, "%s", "192.0.2.20");
    (void)dsd_user_config_retain_input(g_state, loaded);
    g_opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    g_opts->rtl_bias_tee = 1;
    dsd_snapshot_opts_to_user_config_as_run(g_opts, g_state, loaded);
    assert(strcmp(loaded->rtltcp_host, "192.0.2.20") == 0); /* so it would be saved */
    free(loaded);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    dsd_runtime_pump_controls(g_opts, g_state);
    char* saved = whole_text(in_dir("library" SEP "saved_systems.json"));
    assert(strstr(saved, "\"sourceType\":\"usb\"") != NULL && strstr(saved, "192.0.2.20") == NULL);
    assert(strstr(saved, "biasTee") == NULL);
    free(saved);
    leave_wizard();
    end();
    return 0;
}

/* So it is where the session did not take it, and that is said with the reason. */
static int
case_import_without_session_becomes_system(void) {
    begin();
    const dsd_app_library_request request = {
        .config_dir = g_dir, .program = "terminal program", .may_make = may_make_library};
    assert(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
    open_system("6673");
    dsd_app_frontend_runtime_stop();
    import_it(RR_STEP_ERROR);
    expect_error("The import was written but could not be applied to this session. "
                 "Saved as \"SARA Network \xE2\x80\x94 Johnson Co Simulcast\".");
    dsd_app_frontend_runtime_start(g_opts, g_state);
    leave_wizard();
    end();
    return 0;
}

static char g_system_text[256];
static const char* g_changes_as_taken; /* what somebody replaces when the session has the files */

static int
take_and_change(void* user, const dsd_app_rr_apply_payload* payload) {
    (void)user;
    (void)payload;
    if (g_changes_as_taken != NULL) {
        put_new(g_changes_as_taken, GROUPS);
    }
    return 1;
}

static void
note_system(RrWizardCore* core, const RrSharedImport* job) {
    (void)core;
    DSD_SNPRINTF(g_system_text, sizeof g_system_text, "%s", job->system_text);
}

/* So is one that has no file, as of a system without talkgroups. */
static int
case_import_without_files(void) {
    begin();
    const dsd_app_library_request request = {
        .config_dir = g_dir, .program = "terminal program", .may_make = may_make_library};
    assert(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
    RrSharedImport* job = rr_shared_import_new();
    assert(job != NULL);
    job->done = note_system;
    dsd_rr_provenance* record = &job->group_record.rr;
    record->sid = 8;
    DSD_SNPRINTF(record->kind, sizeof record->kind, "%s", "group");
    DSD_SNPRINTF(record->system_name, sizeof record->system_name, "%s", "County");
    const dsd_rr_recipe recipe = {1, DSD_RR_PROTO_TETRA, 421000000LL, 1, 0, 0, 0};
    record->recipe = recipe;
    assert(rr_shared_import_start(job) == 0);
    let_it_finish();
    expect_text(g_system_text, "Saved as \"County\".");
    end();
    return 0;
}

/* ---- The three answers ---- */

static void
expect_options(const char* want) {
    char line[160];
    assert(rr_panel_shared_options_line(rr_wizard_core_options(g_core), rr_wizard_core_plan(g_core), line, sizeof line)
           == 1);
    if (strncmp(line, want, strlen(want)) != 0) {
        DSD_FPRINTF(stderr, "options: \"%s\", not \"%s\"\n", line, want);
        assert(0);
    }
    assert(strlen(line) <= 74U); /* what the panel has on a screen of 80 columns */
}

static int
case_answers(void) {
    static const char* const lines[] = {"p Encrypted: block full+partial   s ", "p Encrypted: keep   s ",
                                        "p Encrypted: block full   s ", "p Encrypted: block full+partial   s "};
    static const int policies[] = {3, 1, 2};
    char* texts[3];
    begin();
    open_system("6673");
    for (int i = 0; i < 4; i++) {
        expect_options(lines[i]);
        const dsd_rr_import_plan* plan = rr_wizard_core_plan(g_core);
        assert(plan != NULL && plan->ok == 1 && plan->group_csv_text != NULL);
        if (i < 3) {
            assert((int)plan->encrypted_tg_policy == policies[i]);
            texts[i] = copy_of(plan->group_csv_text);
        } else {
            assert(strcmp(plan->group_csv_text, texts[0]) == 0);
        }
        assert(rr_panel_handle_key('p') == 1);
    }
    /* Each answer makes a list of its own. */
    assert(strcmp(texts[0], texts[1]) != 0 && strcmp(texts[1], texts[2]) != 0 && strcmp(texts[0], texts[2]) != 0);
    expect_options(lines[1]);
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    note_pair();
    assert(has_text(g_group, texts[1]));
    assert(record_of(g_group).policy == 1 && record_of(g_chan).policy == 1);
    char* record = whole_text(import_path("SARA Network - Johnson Co Simulcast group.csv.rr"));
    assert(strstr(record, "encryption_policy = 1\n") != NULL && strstr(record, "partial_enc_as_de = 0\n") != NULL);
    free(record);
    /* A refresh asks the record, not the wizard. */
    put_new(import_path(g_group), GROUPS);
    start_refresh(0);
    until(RR_STEP_IDLE);
    assert(has_text(g_group, texts[1]) && record_of(g_group).policy == 1);
    change_record(g_group, 2, NULL, NULL);
    start_refresh(0);
    until(RR_STEP_IDLE);
    assert(has_text(g_group, texts[2]) && record_of(g_group).policy == 2);
    for (int i = 0; i < 3; i++) {
        free(texts[i]);
    }
    end();
    return 0;
}

/* ---- The same site again, and names ---- */

static int
case_import_again(void) {
    begin();
    import_first("6673");
    char* list = keep_text(g_group);
    /* The window's names have a long dash: never one of these. */
    put_import("SARA Network \xE2\x80\x94 Johnson Co Simulcast chan.csv", CHANS,
               "kind = chan\nsid = 6673\nsite_ids = 16863\n");
    put_new(import_path(g_group), GROUPS);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 3U && has_text(g_group, list));
    assert(has_text("SARA Network \xE2\x80\x94 Johnson Co Simulcast chan.csv", CHANS));

    /* Other sites in one of the two records: that pair is somebody else's. */
    change_record(g_chan, 0, "16863,23581", NULL);
    put_new(import_path(g_group), GROUPS);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    assert(imports() == 5U && has_text(g_group, GROUPS));
    assert(import_is_there("SARA Network - Johnson Co Simulcast (2) group.csv") == 1);
    assert(import_is_there("SARA Network - Johnson Co Simulcast (2) chan.csv") == 1);
    leave_wizard();

    /* The pair with a number is found again. */
    put_new(import_path("SARA Network - Johnson Co Simulcast (2) group.csv"), GROUPS);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 5U && has_text("SARA Network - Johnson Co Simulcast (2) group.csv", list));

    /* A half alone is no pair. */
    assert(dsd_remove_file(import_path("SARA Network - Johnson Co Simulcast (2) chan.csv")) == 0);
    assert(dsd_remove_file(import_path("SARA Network - Johnson Co Simulcast (2) chan.csv.rr")) == 0);
    put_new(import_path("SARA Network - Johnson Co Simulcast (2) group.csv"), GROUPS);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(has_text("SARA Network - Johnson Co Simulcast (2) group.csv", GROUPS));
    assert(import_is_there("SARA Network - Johnson Co Simulcast (3) group.csv") == 1);
    free(list);
    /* A name with something in it that no file here gets is found again as it was written. */
    list_odd_name();
    const size_t before = imports();
    for (int i = 0; i < 2; i++) {
        open_system("6673");
        import_it(RR_STEP_SYSTEM);
        leave_wizard();
        assert(import_is_there("SARA Network - Johnson_Co Simulcast group.csv") == 1);
        assert(imports() == before + 2U);
    }
#ifndef _WIN32
    /* A backslash is a letter of a name here: this list is somebody else's. */
    list_all_again();
    assert(dsd_remove_tree(import_path("")) == 0 && dsd_mkdir(import_path(""), 0700) == 0);
    import_first("6673");
    dsd_import_record backup = record_of(g_group);
    char text[DSD_IMPORT_RECORD_TEXT_MAX];
    assert(dsd_import_record_text(&backup, text, sizeof text) == 0);
    put_import("backup\\SARA Network - Johnson Co Simulcast group.csv", GROUPS, text);
    char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(g_group));
    assert(dsd_remove_file(import_path(g_group)) == 0 && dsd_remove_file(side) == 0);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(has_text("backup\\SARA Network - Johnson Co Simulcast group.csv", GROUPS));
#endif
    end();
    return 0;
}

static int
case_names(void) {
    static const char* const system[] = {"Kitchen", NULL};
    begin();
    /* A saved system names a file that is not there: it is no new import's. */
    put(store_path("saved_systems.json"),
        systems_naming(system, "groupCsvPath", import_path("SARA Network - Johnson Co Simulcast group.csv")));
    /* And a file of the user's own has a number. */
    put(import_path("SARA Network - Johnson Co Simulcast (2) chan.csv"), CHANS);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(import_is_there("SARA Network - Johnson Co Simulcast (3) group.csv") == 1);
    assert(import_is_there("SARA Network - Johnson Co Simulcast (3) chan.csv") == 1);
    assert(!is_there(import_path("SARA Network - Johnson Co Simulcast group.csv")));
    assert(has_text("SARA Network - Johnson Co Simulcast (2) chan.csv", CHANS));
    assert(imports() == 2U);
    /* Nobody knows what a library that cannot be read names. */
    put_new(store_path("saved_systems.json"), "[{");
    open_system("6673");
    assert(rr_panel_handle_key(KEY_DOWN) == 1 && rr_panel_handle_key(' ') == 1);
    import_it(RR_STEP_ERROR);
    expect_error("The saved systems could not be read, so nothing was imported.");
    assert(imports() == 2U);
    /* Nor one without its mark. */
    assert(dsd_remove_file(store_path("saved_systems.json")) == 0 && dsd_remove_file(store_path("mark")) == 0);
    open_system("6673");
    assert(rr_panel_handle_key(KEY_DOWN) == 1 && rr_panel_handle_key(' ') == 1);
    import_it(RR_STEP_ERROR);
    expect_error("The saved systems could not be read, so nothing was imported.");
    assert(imports() == 2U);
    /* None at all names nothing. */
    managed_folder_empty(in_dir("library" SEP "decryption"));
    managed_folder_empty(in_dir("library"));
    open_system("6673");
    assert(rr_panel_handle_key(KEY_DOWN) == 1 && rr_panel_handle_key(' ') == 1);
    import_it(RR_STEP_SYSTEM);
    assert(imports() == 4U);
    leave_wizard();
    end();
    return 0;
}

/* A hundred imports of one name, of other sites each: the next one gets the next number, and none is touched. */
static int
case_names_many(void) {
    enum { others = 100 };

    char name[96];
    char record[256];
    begin();
    for (int i = 1; i <= others; i++) {
        for (int kind = 0; kind < 2; kind++) {
            char number[16] = "";
            if (i > 1) {
                DSD_SNPRINTF(number, sizeof number, " (%d)", i);
            }
            DSD_SNPRINTF(name, sizeof name, "SARA Network - Johnson Co Simulcast%s %s.csv", number,
                         kind == 0 ? "group" : "chan");
            DSD_SNPRINTF(record, sizeof record, "kind = %s\nsid = 6673\nsite_ids = %d\nsystem_name = SARA Network\n",
                         kind == 0 ? "group" : "chan", 20000 + i);
            put_import(name, kind == 0 ? GROUPS : CHANS, record);
        }
    }
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 2U * others + 2U);
    assert(import_is_there("SARA Network - Johnson Co Simulcast (101) group.csv") == 1);
    assert(has_text("SARA Network - Johnson Co Simulcast (100) group.csv", GROUPS));
    assert(has_text("SARA Network - Johnson Co Simulcast group.csv", GROUPS));
    end();
    return 0;
}

/* ---- A half that RadioReference has nothing for any more ---- */

static int
case_import_keeps(void) {
    begin();
    import_first("220");
    dsd_runtime_pump_controls(g_opts, g_state); /* what that sent is done, and has no part in the rest */
    expect_file(g_opts->chan_in_file, import_path(g_chan));
    g_opts->chan_in_file[0] = '\0';
    change_record(g_chan, 1, NULL, "The good map");
    put_new(import_path(g_chan), CHANS);
    list_no_channels();
    open_system("220");
    /* The session does not take the map that would stay: nothing is changed, and the wizard goes on. */
    g_opts->next_start.pending = DSD_NEXT_START_TRUNK_SCAN | DSD_NEXT_START_TRUNK_SCAN_TARGETS;
    g_opts->next_start.trunk_scan_enabled = 1;
    g_opts->next_start.trunk_scan_list_count = 1;
    DSD_SNPRINTF(g_opts->next_start.trunk_scan_lists[0].path, sizeof g_opts->next_start.trunk_scan_lists[0].path, "%s",
                 "targets.csv");
    char* list = keep_text(g_group);
    put_new(import_path(g_group), GROUPS);
    import_it(RR_STEP_SYSTEM);
    expect_status("trunking.chan_csv cannot be combined with trunk_scan.enabled.");
    assert(has_text(g_group, GROUPS) && record_of(g_chan).rr.recipe.tune_hz == 851012500);
    DSD_MEMSET(&g_opts->next_start, 0, sizeof g_opts->next_start);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(g_opts->chan_in_file[0] == '\0');
    import_it(RR_STEP_SYSTEM);
    assert(has_text(g_group, list));
    free(list);
    expect_status(
        "Imported Hillsborough Count. Its earlier channel map is kept: RadioReference has no usable one now.");
    leave_wizard();
    assert(imports() == 2U && has_text(g_chan, CHANS));
    const dsd_import_record kept = record_of(g_chan);
    assert(kept.policy == 1 && kept.rr.imported_at == 1700000000);
    expect_text(kept.name, "The good map");
    assert(kept.rr.recipe.present == 1 && kept.rr.recipe.tune_hz == record_of(g_group).rr.recipe.tune_hz);
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->chan_in_file, import_path(g_chan));
    /* One that does not load keeps its name for itself, and the new half gets another. */
    put_new(import_path(g_chan), "channel,frequency\n");
    open_system("220");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 3U && has_text(g_chan, "channel,frequency\n"));
    assert(import_named("(2) group.csv", 0)[0] != '\0' && import_named("(2) chan.csv", 0)[0] == '\0');
    end();
    return 0;
}

/* A map that stays can be larger than any store of the library, and when it cannot be copied nothing is imported. */
static int
case_import_keeps_large(void) {
    enum { large = 17 * 1024 * 1024 };

    begin();
    import_first("220");
    dsd_runtime_pump_controls(g_opts, g_state);
    char* map = (char*)malloc((size_t)large + 1U);
    assert(map != NULL);
    DSD_MEMSET(map, '\n', (size_t)large);
    DSD_MEMCPY(map, CHANS, sizeof CHANS - 1U);
    map[large] = '\0';
    put_new(import_path(g_chan), map);
    free(map);
    put_new(import_path(g_group), GROUPS);
    list_no_channels();
    g_copy_fails = " chan.csv";
    open_system("220");
    import_it(RR_STEP_ERROR);
    char want[256];
    DSD_SNPRINTF(
        want, sizeof want,
        "The import files could not be written. The earlier channel map would stay, but could not be read: %s.",
        strerror(EACCES));
    expect_error(want);
    assert(imports() == 2U && has_text(g_group, GROUPS));
    /* One that is gone at that moment is no failure: what is there is looked at again. */
    g_copy_fails = " chan.csv";
    g_copy_gone = 1;
    open_system("220");
    import_it(RR_STEP_SYSTEM);
    expect_status(
        "Imported Hillsborough Count. Its earlier channel map is kept: RadioReference has no usable one now.");
    leave_wizard();
    dsd_stat_t st;
    assert(g_copy_fails == NULL && imports() == 2U && !has_text(g_group, GROUPS));
    assert(dsd_stat_path(import_path(g_chan), &st) == 0 && (long long)st.st_size == (long long)large);
    end();
    return 0;
}

/* ---- Another program meanwhile ---- */

static const char* g_late_text = GROUPS;

/* Asked before each step of a change (dsd_app_import_change_steps_for_test()). */
static const char* g_comes_first; /* what somebody puts there right before the lock is taken */
static const char* g_with_record; /* and its record, unless NULL */
static const char* g_comes_after; /* what somebody puts there once the lock is given back */
static int g_stop_at_move;        /* the program ends at this move; 0 for none */

static dsd_app_import_fate
before_step(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    (void)to;
    if (step == DSD_APP_IMPORT_STEP_LOCK && g_comes_first != NULL) {
        put_new(g_comes_first, CHANS);
        if (g_with_record != NULL) {
            char side[DSD_TEST_PATH_MAX + 4];
            DSD_SNPRINTF(side, sizeof side, "%s.rr", g_comes_first);
            put_new(side, g_with_record);
        }
        g_comes_first = NULL;
    }
    if (step == DSD_APP_IMPORT_STEP_REMOVE && g_comes_after != NULL) {
        put_new(g_comes_after, g_late_text);
        g_comes_after = NULL;
    }
    if (step == DSD_APP_IMPORT_STEP_MOVE && g_stop_at_move > 0) {
        g_stop_at_move--;
        if (g_stop_at_move == 0) {
            _Exit(9);
        }
    }
    return DSD_APP_IMPORT_STEP_GO;
}

static int
case_import_races(void) {
    dsd_test_process* other = start_waiting_holder();
    begin();
    dsd_app_import_change_steps_for_test(before_step);
    /* The name is taken between the choice and the lock. */
    g_comes_first = import_path("SARA Network - Johnson Co Simulcast chan.csv");
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 2U && has_text("SARA Network - Johnson Co Simulcast chan.csv", CHANS));
    assert(import_is_there("SARA Network - Johnson Co Simulcast (2) group.csv") == 1);
    assert(import_is_there("SARA Network - Johnson Co Simulcast (2) chan.csv") == 1);
    assert(g_comes_first == NULL);
    /* What would be replaced is the import of another site by then: that is looked at anew, and stays. */
    char* list = keep_text("SARA Network - Johnson Co Simulcast (2) chan.csv");
    g_comes_first = import_path("SARA Network - Johnson Co Simulcast (2) chan.csv");
    g_with_record = "kind = chan\nsid = 6673\nsite_ids = 23581\n";
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(g_comes_first == NULL && imports() == 4U);
    assert(has_text("SARA Network - Johnson Co Simulcast (2) chan.csv", CHANS));
    expect_text(record_of("SARA Network - Johnson Co Simulcast (2) chan.csv").rr.site_ids, "23581");
    assert(has_text("SARA Network - Johnson Co Simulcast (3) chan.csv", list));
    assert(import_is_there("SARA Network - Johnson Co Simulcast (3) group.csv") == 1);
    free(list);
    /* The lock is held for too long. */
    open_system("6673");
    holder_takes_lock();
    import_it(RR_STEP_ERROR);
    expect_status(""); /* not "Saving the import..." under the error */
    expect_error("The import files could not be written. The imports folder is locked by another program; try again.");
    let_go(other);
    dsd_app_import_change_steps_for_test(NULL);
    end();
    return 0;
}

/* The window's session uses the file that would be replaced. */
static int
case_import_in_use(void) {
    dsd_test_process* window = start_user("imports" SEP "SARA Network - Johnson Co Simulcast chan.csv");
    begin();
    import_first("6673");
    char* list = keep_text(g_group);
    put_new(import_path(g_group), GROUPS);
    user_goes_on();
    open_system("6673");
    import_it(RR_STEP_ERROR);
    expect_error("The import files could not be written. SARA Network - Johnson Co Simulcast group.csv or its channel "
                 "map is in use by the desktop window.");
    assert(has_text(g_group, GROUPS) && imports() == 2U);
    let_go(window);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(has_text(g_group, list));
    free(list);
    end();
    return 0;
}

/* The commands are reserved through this (tests/CMakeLists.txt). */
#undef dsd_managed_reserve
int dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);

static const char* g_changes_before_lease;
static int g_locked_before_lease;

int
test_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out) {
    if (g_changes_before_lease != NULL && count > 0U) {
        put_new(g_changes_before_lease, g_late_text);
        g_changes_before_lease = NULL;
    }
    if (g_locked_before_lease && count > 0U) {
        g_locked_before_lease = 0;
        holder_takes_lock();
    }
    return dsd_managed_reserve(paths, count, export_path, out);
}

/* The window replaces a file between the import and the moment the session has it. */
static int
case_import_late_change(void) {
    begin();
    g_changes_before_lease = import_path("SARA Network - Johnson Co Simulcast group.csv");
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    static const char sentence[] = "Johnson Co Simulcast changed meanwhile. Open the list again.";
    expect_status(sentence);
    dsd_runtime_pump_controls(g_opts, g_state); /* nothing was sent */
    assert(g_opts->group_in_file[0] == '\0' && g_opts->chan_in_file[0] == '\0');
    leave_wizard();
    /* A longer list is another one too. */
    import_first("6673");
    expect_status("Cancelled.");
    char* list = keep_text(g_group);
    const size_t size = strlen(list) + sizeof "9,A,Late\n";
    char* longer = (char*)malloc(size);
    assert(longer != NULL);
    DSD_SNPRINTF(longer, size, "%s9,A,Late\n", list);
    g_late_text = longer;
    g_changes_before_lease = import_path(g_group);
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    expect_status(sentence);
    leave_wizard();
    /* Its record alone is enough. */
    static char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(g_group));
    g_late_text = "kind = group\nsid = 6673\nsite_ids = 16863\n";
    g_changes_before_lease = side;
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    expect_status(sentence);
    leave_wizard();
    /* And at the moment the import is through, before anybody could look what is there. */
    dsd_app_import_change_steps_for_test(before_step);
    g_comes_after = side;
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    assert(g_comes_after == NULL);
    expect_status(sentence);
    leave_wizard();
    dsd_app_import_change_steps_for_test(NULL);
    free(list);
    free(longer);
    end();
    return 0;
}

/* A file that somebody changes before the system is saved: said once, by the session's answer or for the system. */
static int
case_import_changed_before_saved(void) {
    begin();
    const dsd_app_library_request request = {
        .config_dir = g_dir, .program = "terminal program", .may_make = may_make_library};
    assert(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
    static const char text[] = "DEC,Mode,Name\n1,D,A\n";
    for (int after = 0; after < 2; after++) {
        RrSharedImport* job = rr_shared_import_new();
        assert(job != NULL);
        job->done = note_system;
        job->hooks.apply = take_and_change;
        DSD_SNPRINTF(job->stem, sizeof job->stem, "County %d", after);
        job->group_text = copy_of(text);
        job->group_len = sizeof text - 1U;
        job->group_record.rr.sid = 8;
        DSD_SNPRINTF(job->group_record.rr.kind, sizeof job->group_record.rr.kind, "%s", "group");
        char name[32];
        DSD_SNPRINTF(name, sizeof name, "County %d group.csv", after);
        g_changes_before_lease = after ? NULL : import_path(name);
        g_changes_as_taken = after ? import_path(name) : NULL;
        assert(rr_shared_import_start(job) == 0);
        let_it_finish();
        expect_text(g_system_text, after ? "Not in your systems: its files changed meanwhile." : "");
    }
    g_changes_as_taken = NULL;
    end();
    return 0;
}

/* The files are there, and the session cannot have them now: the reason is said. */
static int
case_import_refused(void) {
    dsd_test_process* other = start_waiting_holder();
    begin();
    g_locked_before_lease = 1;
    open_system("6673");
    import_it(RR_STEP_ERROR);
    expect_status("");
    expect_error("The import was written but could not be applied to this session: a file is locked by another "
                 "program; try again.");
    let_go(other);
    assert(imports() == 2U);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(g_opts->group_in_file[0] == '\0');
    end();
    return 0;
}

/* What was put in cannot be looked up: the session gets nothing, rather than an import that lacks a file. */
static int
case_import_not_told(void) {
    begin();
    g_installed_untold = 1;
    open_system("6673");
    import_it(RR_STEP_ERROR);
    expect_error("The import was written but could not be applied to this session.");
    g_installed_untold = 0;
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(imports() == 2U && g_opts->group_in_file[0] == '\0' && g_opts->chan_in_file[0] == '\0');
    /* A job that cannot be started leaves no "Saving..." behind either. */
    open_system("6673");
    ui_job_fail_next_start_for_test();
    import_it(RR_STEP_ERROR);
    expect_status("");
    leave_wizard();
    start_refresh(0);
    ui_job_fail_next_start_for_test();
    until(RR_STEP_ERROR);
    expect_status("");
    leave_wizard();
    end();
    return 0;
}

/* What the decoder says of the import stays on the status line. */
static int
case_import_answered(void) {
    begin();
    ui_menu_open_async(g_opts, g_state);
    open_system("6673");
    import_it_slowly();
    assert(rr_wizard_core_step(g_core) == RR_STEP_SYSTEM);
    expect_toast();
    leave_wizard();
    /* But that a half stays is said after it, since the decoder does not know. */
    open_system("220");
    import_it_slowly();
    leave_wizard();
    list_no_channels();
    open_system("220");
    import_it_slowly();
    expect_status(
        "Imported Hillsborough Count. Its earlier channel map is kept: RadioReference has no usable one now.");
    leave_wizard();
    end();
    return 0;
}

/* The session ended while the wizard was open. */
static int
case_import_no_session(void) {
    begin();
    open_system("6673");
    dsd_app_frontend_runtime_stop();
    import_it(RR_STEP_ERROR);
    expect_error("The import was written but could not be applied to this session.");
    assert(imports() == 2U);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    end();
    return 0;
}

/* A terminal that is stopped at the move g_word of its import, a number. */
static int
second_stops(void) {
    int move = 0;
    assert(dsd_parse_int_strict(g_word, 10, 1, 9, &move) == 0);
    terminal_begin();
    sign_in();
    dsd_app_import_change_steps_for_test(before_step);
    g_stop_at_move = move;
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    return 0; /* it was not */
}

/* What the folder of the imports has in it, by itself: a list of the imports shows no file without a record. */
typedef struct {
    int files;
    int records;
    char* texts[8]; /* of the files, in their order */
    char names[8][96];
} folder_look;

static int
look_at_file(const char* name, void* user) {
    folder_look* look = (folder_look*)user;
    const size_t len = strlen(name);
    if (len > 3U && strcmp(name + len - 3U, ".rr") == 0) {
        look->records++;
        return 0;
    }
    assert(len > 4U && strcmp(name + len - 4U, ".csv") == 0 && look->files < 8 && len < sizeof look->names[0]);
    DSD_SNPRINTF(look->names[look->files], sizeof look->names[0], "%s", name);
    look->texts[look->files] = whole_text(import_path(name));
    look->files++;
    return 0;
}

/* Whatever a terminal leaves that ends in the middle is whole and has its record, and the user can import again. */
static int
case_import_stopped(void) {
    enum { moves = 4 };

    static const char* const k_moves[moves] = {"1", "2", "3", "4"};
    static folder_look looks[moves];
    make_library();
    for (int i = 0; i < moves; i++) {
        assert(dsd_test_process_wait(start_second("stop", k_moves[i])) == 9);
        assert(dsd_dir_list(import_path(""), look_at_file, &looks[i]) == 0);
        assert(looks[i].records >= looks[i].files);
        for (int k = 0; k < looks[i].files; k++) {
            assert(import_is_there(looks[i].names[k]) == 1);
        }
    }
    begin();
    const size_t left = imports();
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    expect_status("Imported Johnson Co Simulcast.");
    dsd_runtime_pump_controls(g_opts, g_state);
    leave_wizard();
    assert(imports() >= left);
    /* That one is complete, and each file that was left is the same whole one. */
    char* list = whole_text(g_opts->group_in_file);
    char* map = whole_text(g_opts->chan_in_file);
    assert(strlen(list) > 100U && strlen(map) > 30U);
    for (int i = 0; i < moves; i++) {
        for (int k = 0; k < looks[i].files; k++) {
            const int is_list = strstr(looks[i].names[k], " group.csv") != NULL;
            assert(strcmp(looks[i].texts[k], is_list ? list : map) == 0);
            free(looks[i].texts[k]);
        }
    }
    free(list);
    free(map);
    end();
    return 0;
}

/* The same over an earlier import: each file is whole and has its record, one may be new and one old, and to import again
   puts that right. */
static int
case_import_stopped_over(void) {
    enum { moves = 4 };

    static const char* const k_moves[moves] = {"1", "2", "3", "4"};
    static const char* const names[] = {"SARA Network - Johnson Co Simulcast group.csv",
                                        "SARA Network - Johnson Co Simulcast chan.csv"};
    static const char* const old[] = {GROUPS, CHANS};
    static const char* const records[] = {"kind = group\nsid = 6673\nsite_ids = 16863\n",
                                          "kind = chan\nsid = 6673\nsite_ids = 16863\n"};
    make_library();
    for (int i = 0; i < moves; i++) {
        for (int k = 0; k < 2; k++) {
            put_import(names[k], old[k], records[k]);
        }
        assert(dsd_test_process_wait(start_second("stop", k_moves[i])) == 9);
        for (int k = 0; k < 2; k++) {
            assert(import_is_there(names[k]) == 1);
            char* text = whole_text(import_path(names[k]));
            assert(strcmp(text, old[k]) == 0 || strlen(text) > strlen(old[k]));
            assert(text[strlen(text) - 1U] == '\n');
            free(text);
        }
    }
    begin();
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(imports() == 2U && !has_text(names[0], GROUPS) && !has_text(names[1], CHANS));
    end();
    return 0;
}

/* Where files cannot be locked nothing of the imports is changed: the wizard says so before it makes a folder or a file,
   and so do an install and a refresh by themselves. */
static int
case_no_locks(void) {
    static const char text_new[] = "no list";
    assert(dsd_test_isolate_env(g_marks) == 0);
    g_no_locks = 1;
    COLS = 80;
    LINES = 24;
    session_open();
    char config[DSD_TEST_PATH_MAX];
    char list[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(config, sizeof config, g_marks, "dsd-neo") == 0 && dsd_mkdir(config, 0700) == 0);
    assert(dsd_test_path_join(list, sizeof list, dsd_user_imports_dir(), "a.csv") == 0);
    assert(dsd_managed_share(config, "terminal program") == DSD_MANAGED_NO_LOCKS);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    sign_in();
    open_system("6673");
    assert(rr_panel_handle_key('\n') == 1);
    assert(!ui_job_active());
    expect_error("The import files could not be written. The imports folder is read-only: its file system has no locks "
                 "between programs.");
    assert(!is_there(dsd_user_imports_dir()));
    dsd_rr_provenance prov;
    DSD_MEMSET(&prov, 0, sizeof prov);
    const dsd_app_import_file file = {list, text_new, sizeof text_new - 1U, &prov, NULL};
    assert(dsd_app_import_install(&file, 1U, NULL) == DSD_APP_IMPORT_NOT_NOW);
    assert(dsd_app_import_replace_checked(list, text_new, sizeof text_new - 1U, 0, NULL) == DSD_APP_IMPORT_NOT_NOW);
    assert(!is_there(dsd_user_imports_dir()));
    rr_panel_shutdown();
    ui_overlays_shutdown();
    dsd_app_frontend_runtime_stop();
    session_close();
    (void)dsd_remove_tree(config);
    return 0;
}

static const char*
no_lists(void) {
    return "saved lists are unavailable";
}

/* A program without lists, whose guard refuses each change: that is asked first as well. */
static int
case_no_lists(void) {
    assert(dsd_test_isolate_env(g_marks) == 0);
    COLS = 80;
    LINES = 24;
    session_open();
    dsd_app_imports_set_guard(no_lists);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    sign_in();
    open_system("6673");
    assert(rr_panel_handle_key('\n') == 1);
    expect_error("The import files could not be written. The imports folder is not to be changed now: saved lists are "
                 "unavailable.");
    assert(!is_there(dsd_user_imports_dir()));
    rr_panel_shutdown();
    ui_overlays_shutdown();
    dsd_app_frontend_runtime_stop();
    dsd_app_imports_set_guard(NULL);
    session_close();
    return 0;
}

/* ---- A refresh ---- */

static int
case_refresh(void) {
    begin();
    import_first("6673");
    dsd_runtime_pump_controls(g_opts, g_state);
    char* list = keep_text(g_group);
    char* map = keep_text(g_chan);
    change_record(g_group, 0, NULL, "My groups");
    change_record(g_chan, 0, NULL, NULL);
    put_new(import_path(g_group), GROUPS);
    put_new(import_path(g_chan), CHANS);
    const int lists = asked_for("getTrsTalkgroups");
    const int sites = asked_for("getTrsSites");
    const int details = asked_for("getTrsDetails");
    start_refresh(0);
    until(RR_STEP_IDLE);
    assert(rr_panel_active() == 0);
    expect_status("Refreshed SARA Network - Johnson Co...; the session reloads it if in use.");
    /* One fetch for both, and both are new, with what only the record knew. */
    assert(asked_for("getTrsTalkgroups") == lists + 1 && asked_for("getTrsSites") == sites + 1
           && asked_for("getTrsDetails") == details + 1);
    assert(has_text(g_group, list) && has_text(g_chan, map) && imports() == 2U);
    const dsd_import_record record = record_of(g_group);
    expect_text(record.name, "My groups");
    assert(record.rr.imported_at > 1700000000 && record.rr.recipe.tune_hz == 851012500);
    assert(record_of(g_chan).rr.imported_at == record.rr.imported_at);
    free(list);
    free(map);
    end();
    return 0;
}

/* The talkgroup of the first row of the list @p name. */
static uint32_t
first_talkgroup(const char* name) {
    char* text = whole_text(import_path(name));
    const char* row = strchr(text, '\n');
    char* end = NULL;
    assert(row != NULL);
    const unsigned long id = strtoul(row + 1, &end, 10);
    assert(end != row + 1 && *end == ',' && id > 0U);
    free(text);
    return (uint32_t)id;
}

/* What the session has goes into its tables again, also when it names the files in another way than the browser. */
static int
case_refresh_reloads(void) {
    char list[DSD_TEST_PATH_MAX];
    char map[DSD_TEST_PATH_MAX];
    dsd_tg_policy_lookup found = {0};
    char real[64];
    begin();
    import_first("6673");
    dsd_runtime_pump_controls(g_opts, g_state);
    const uint32_t listed = first_talkgroup(g_group);
    assert(listed != 101U && dsd_tg_policy_lookup_id(g_state, listed, &found) == 0);
    assert(found.match != DSD_TG_POLICY_MATCH_NONE && found.entry.name[0] != '\0');
    DSD_SNPRINTF(real, sizeof real, "%s", found.entry.name);
    const long long tuned = (long long)g_state->trunk_chan_map[1];
    assert(tuned != 451000000);
    put_new(import_path(g_group), GROUPS);
    put_new(import_path(g_chan), CHANS);
    DSD_SNPRINTF(list, sizeof list, "%s" SEP "." SEP "%s", in_dir("imports"), g_group);
    DSD_SNPRINTF(map, sizeof map, "%s" SEP "." SEP "%s", in_dir("imports"), g_chan);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, list) > 0);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, map) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert((long long)g_state->trunk_chan_map[1] == 451000000);
    assert(dsd_tg_policy_lookup_id(g_state, 101U, &found) == 0 && strcmp(found.entry.name, "North") == 0);
    start_refresh(0);
    until(RR_STEP_IDLE);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert((long long)g_state->trunk_chan_map[1] == tuned);
    assert(dsd_tg_policy_lookup_id(g_state, 101U, &found) == 0 && strcmp(found.entry.name, "North") != 0);
    assert(dsd_tg_policy_lookup_id(g_state, listed, &found) == 0 && found.match != DSD_TG_POLICY_MATCH_NONE);
    expect_text(found.entry.name, real);
    expect_text(g_opts->group_in_file, list); /* as it was named */
    expect_text(g_opts->chan_in_file, map);
    /* One that the session does not have is left alone. */
    put_import("Other map.csv", CHANS, "kind = chan\nsid = 0\n");
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, import_path("Other map.csv")) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    start_refresh(0);
    until(RR_STEP_IDLE);
    dsd_runtime_pump_controls(g_opts, g_state);
    assert((long long)g_state->trunk_chan_map[1] == 451000000);
    end();
    return 0;
}

/* With files that are not shared a frontend posts the session's own text of the path, and nothing else is reloaded. */
static int
case_refresh_reloads_unshared(void) {
    dsd_tg_policy_lookup found = {0};
    char list[DSD_TEST_PATH_MAX];
    char map[DSD_TEST_PATH_MAX];
    session_open();
    assert(dsd_managed_current_mode() == DSD_MANAGED_UNSHARED);
    put(import_path("list.csv"), GROUPS);
    put(import_path("map.csv"), CHANS);
    DSD_SNPRINTF(list, sizeof list, "%s" SEP "." SEP "list.csv", in_dir("imports"));
    DSD_SNPRINTF(map, sizeof map, "%s" SEP "." SEP "map.csv", in_dir("imports"));
    dsd_app_frontend_runtime_start(g_opts, g_state);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, list) > 0);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, map) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    put(import_path("list.csv"), "id,mode,name\n101,A,South\n");
    put(import_path("map.csv"), "channel,frequency\n1,452000000\n");
    for (int same = 0; same < 2; same++) {
        const char* posted_list = same ? list : import_path("list.csv");
        const char* posted_map = same ? map : import_path("map.csv");
        assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, posted_list) > 0);
        assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD, posted_map) > 0);
        dsd_runtime_pump_controls(g_opts, g_state);
        assert(dsd_tg_policy_lookup_id(g_state, 101U, &found) == 0);
        expect_text(found.entry.name, same ? "South" : "North");
        assert((long long)g_state->trunk_chan_map[1] == (same ? 452000000 : 451000000));
    }
    dsd_app_frontend_runtime_stop();
    session_close();
    return 0;
}

/* A talkgroup list whose record names no site is refreshed too, also
   when a newer program has written keys nobody here knows. */
static int
case_refresh_without_sites(void) {
    begin();
    import_first("6673");
    char* list = keep_text(g_group);
    put_import(g_group, GROUPS,
               "kind = group\nsid = 6673\npartial_enc_as_de = 1\nsystem_name = SARA Network\nimported_at = 1700000000\n"
               "colour = blue\n");
    assert(record_of(g_group).unknown == 1);
    start_refresh(0);
    until(RR_STEP_IDLE);
    assert(has_text(g_group, list) && record_of(g_group).rr.imported_at > 1700000000);
    free(list);
    end();
    return 0;
}

/* A file that cannot be made again stays, and the sentence says so; a list needs no site for it. */
static int
case_refresh_stays(void) {
    begin();
    import_first("220");
    char* list = keep_text(g_group);
    put_new(import_path(g_group), GROUPS);
    put_new(import_path(g_chan), CHANS);
    list_no_channels();
    start_refresh(0);
    until(RR_STEP_IDLE);
    expect_status("Refreshed Hillsboro...; its channel map stays: there is no data for it.");
    assert(has_text(g_group, list) && has_text(g_chan, CHANS));
    /* Nor is there a talkgroup now: nothing is changed. */
    put_new(import_path(g_group), GROUPS);
    g_talkgroups = k_no_talkgroups;
    start_refresh(0);
    until(RR_STEP_ERROR);
    expect_status(""); /* RadioReference's own stage is over */
    expect_error("Talkgroup list: None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored "
                 "copy was kept. Channel map: RadioReference has no data for this file any more.");
    assert(has_text(g_group, GROUPS) && has_text(g_chan, CHANS));
    list_all_again();
    /* The site is gone: the list is the system's. */
    change_record(g_group, 0, "999999", NULL);
    change_record(g_chan, 0, "999999", NULL);
    start_refresh(0);
    until(RR_STEP_IDLE);
    expect_status("Refreshed Hillsboro...; its channel map stays: its site is not listed.");
    assert(has_text(g_group, list) && has_text(g_chan, CHANS));
    free(list);
    /* The decoder reloads the list before the answer is seen: that the map stays is said after it. */
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, import_path(g_group)) > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    ui_menu_open_async(g_opts, g_state);
    ui_menu_tick(g_opts, g_state);
    start_refresh(0);
    until_saving();
    answer_slowly();
    expect_status("Refreshed Hillsboro...; its channel map stays: its site is not listed.");
    /* A map whose record knows the system, but not the sites. */
    change_record(g_chan, 0, "", NULL);
    start_refresh(0);
    until(RR_STEP_IDLE);
    expect_status("Refreshed Hillsboro...; its channel map stays: its sites are not recorded.");
    /* A record that rules it out: nothing is asked. */
    assert(dsd_remove_file(import_path(g_group)) == 0);
    char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(g_group));
    assert(dsd_remove_file(side) == 0);
    change_record(g_chan, 0, "217,0", NULL);
    const int asked = asked_for(NULL);
    start_refresh(0);
    until(RR_STEP_ERROR);
    expect_error("Its list of sites is not complete. Import the system again to refresh it.");
    change_record(g_chan, 0, "217,217", NULL); /* one that is there twice tells no two sites */
    start_refresh(0);
    until(RR_STEP_ERROR);
    expect_error("Its list of sites is not complete. Import the system again to refresh it.");
    change_record(g_chan, 0, "", NULL);
    start_refresh(0);
    until(RR_STEP_ERROR);
    expect_error("This channel map does not record its sites. Import the system again to refresh it.");
    assert(asked_for(NULL) == asked);
    end();
    return 0;
}

/* The window changes or removes a file after the user saw the list: before the fetch, or while it runs. */
static int
case_refresh_changed(void) {
    static const char sentence[] = "The file changed while it was refreshing, so it was left as it is.";
    begin();
    import_first("6673");
    put_new(import_path(g_chan), CHANS);
    /* Before. */
    rr_panel_open_library(g_opts, g_state);
    let_it_finish();
    pick(0);
    put_new(import_path(g_group), GROUPS);
    pick(1);
    until(RR_STEP_ERROR);
    expect_error(sentence);
    assert(has_text(g_group, GROUPS) && has_text(g_chan, CHANS));
    /* During: the answers are taken in the next frames. */
    start_refresh(0);
    put_new(import_path(g_chan), "channel,frequency\n1,452000000\n");
    until(RR_STEP_ERROR);
    expect_error(sentence);
    assert(has_text(g_group, GROUPS) && has_text(g_chan, "channel,frequency\n1,452000000\n"));
    /* Only its record. */
    start_refresh(0);
    change_record(g_chan, 1, NULL, NULL);
    until(RR_STEP_ERROR);
    expect_error(sentence);
    assert(has_text(g_group, GROUPS) && record_of(g_chan).policy == 1);
    /* Gone: it does not come back. */
    start_refresh(0);
    char side[DSD_TEST_PATH_MAX + 4];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", import_path(g_chan));
    assert(dsd_remove_file(import_path(g_chan)) == 0 && dsd_remove_file(side) == 0);
    until(RR_STEP_ERROR);
    expect_error(sentence);
    assert(has_text(g_group, GROUPS) && import_is_there(g_chan) == 0);
    end();
    return 0;
}

static int
case_refresh_not_now(void) {
    dsd_test_process* window = start_user("imports" SEP "SARA Network - Johnson Co Simulcast chan.csv");
    begin();
    import_first("6673");
    put_new(import_path(g_group), GROUPS);
    user_goes_on();
    start_refresh(0);
    until(RR_STEP_ERROR);
    expect_error("The file was left as it is: it is in use by the desktop window.");
    assert(has_text(g_group, GROUPS));
    let_go(window);
    /* Esc while it is fetched: nothing comes of it, though the answers arrive. */
    atomic_store(&g_gate, 1);
    start_refresh(0);
    await(&g_at_gate, 1);
    assert(rr_panel_handle_key(27) == 1);
    until(RR_STEP_IDLE);
    atomic_store(&g_gate, 0);
    await(&g_at_gate, 0);
    /* The next system is asked for by the same thread, so what came before it has been delivered. */
    open_system("6673");
    leave_wizard();
    assert(has_text(g_group, GROUPS) && !rr_panel_active());
    /* The account is not there. */
    rr_wizard_core_set_password(g_core, "");
    start_refresh(0);
    until(RR_STEP_ERROR);
    assert(strstr(rr_wizard_core_error_text(g_core), " first.") != NULL);
    leave_wizard();
    end();
    return 0;
}

/* ---- The sentences ---- */

static void
expect_refreshed(const RrSharedRefresh* job, const char* want) {
    char text[512];
    char line[600];
    UiTextSlice rows[2];
    size_t consumed = 0;
    (void)rr_shared_refresh_text(job, text, sizeof text);
    expect_text(text, want);
    DSD_SNPRINTF(line, sizeof line, "Status: %s", text);
    (void)ui_text_wrap(line, 45, 2, rows, &consumed);
    if (consumed != strlen(line)) { /* the two rows of the menu, which is there once the panel has gone */
        DSD_FPRINTF(stderr, "too long: \"%s\"\n", text);
        assert(0);
    }
}

static int
case_sentences(void) {
    static const struct {
        dsd_rr_refresh_outcome outcome;
        const char* want;
    } stays[] = {
        {DSD_RR_REFRESH_NONE_LISTED, "there is no data for it."},
        {DSD_RR_REFRESH_SITES_GONE, "its site is not listed."},
        {DSD_RR_REFRESH_SITE_SHARED, "two sites have its id."},
        {DSD_RR_REFRESH_NO_USABLE_ID, "no ID in it can be used."},
        {DSD_RR_REFRESH_NO_MEMORY, "out of memory."},
        {DSD_RR_REFRESH_NO_ORIGIN, "it could not be made."},
        {DSD_RR_REFRESH_NOT_MADE, "it could not be made."},
    };

    assert(dsd_test_setenv("DSD_FORCE_ASCII", "1", 1) == 0);
    RrSharedRefresh* job = rr_shared_refresh_new();
    assert(job != NULL);
    job->count = 2U;
    DSD_SNPRINTF(job->name, sizeof job->name, "%s", "Metro Public Safety of the North and all its islands");
    DSD_SNPRINTF(job->there[0].record.rr.kind, sizeof job->there[0].record.rr.kind, "%s", "group");
    DSD_SNPRINTF(job->there[1].record.rr.kind, sizeof job->there[1].record.rr.kind, "%s", "chan");
    job->results[0].outcome = DSD_RR_REFRESH_DONE;
    for (size_t i = 0; i < sizeof stays / sizeof stays[0]; i++) {
        char want[256];
        job->results[1].outcome = stays[i].outcome;
        DSD_SNPRINTF(want, sizeof want, "Refreshed Metro Pub...; its channel map stays: %s", stays[i].want);
        expect_refreshed(job, want);
        /* The same of the other half, whose name is longer. */
        job->results[1].outcome = DSD_RR_REFRESH_DONE;
        job->results[0].outcome = stays[i].outcome;
        DSD_SNPRINTF(want, sizeof want, "Refreshed Metro Pub...; its talkgroup list stays: %s", stays[i].want);
        expect_refreshed(job, want);
        job->results[0].outcome = DSD_RR_REFRESH_DONE;
    }
    job->results[1].outcome = DSD_RR_REFRESH_IDS_INCOMPLETE;
    expect_refreshed(job, "Refreshed Metro Pub...; its channel map stays: its list of sites is not complete.");
    job->there[1].record.rr.sid = 7;
    job->results[1].outcome = DSD_RR_REFRESH_NO_ORIGIN;
    expect_refreshed(job, "Refreshed Metro Pub...; its channel map stays: its sites are not recorded.");
    job->results[1].outcome = DSD_RR_REFRESH_DONE;
    expect_refreshed(job, "Refreshed Metro Public Safety of th....");
    job->pushed = 1;
    expect_refreshed(job, "Refreshed Metro Public Safety of th...; the session reloads it if in use.");
    rr_shared_refresh_free(job);

    /* What cannot be named is told from what has no number left. */
    static RrSharedImport import;
    char text[512];
    import.result.outcome = DSD_APP_LIBRARY_PAIR_NO_NAME;
    rr_shared_import_error(&import, text, sizeof text);
    expect_text(text, "Every number for this name is taken. Delete an import of it first.");
    import.result.outcome = DSD_APP_LIBRARY_PAIR_TOO_LONG;
    rr_shared_import_error(&import, text, sizeof text);
    expect_text(text, "The import files could not be written. The path of the imports folder is too long for their "
                      "names.");
    import.result.outcome = DSD_APP_LIBRARY_PAIR_NOT_KEPT;
    DSD_SNPRINTF(import.result.refusal, sizeof import.result.refusal, "%s", "Permission denied");
    rr_shared_import_error(&import, text, sizeof text);
    expect_text(text, "The import files could not be written. The earlier talkgroup list would stay, but could not be "
                      "read: Permission denied.");
    import.result.outcome = DSD_APP_LIBRARY_PAIR_NO_MEMORY;
    rr_shared_import_error(&import, text, sizeof text);
    expect_text(text, "The import files could not be written. Out of memory.");
    return 0;
}

/* ---- Beside the window ---- */

#define WINDOW_GROUP "SARA \xE2\x80\x94 Johnson group.csv"
#define WINDOW_CHAN  "SARA \xE2\x80\x94 Johnson chan.csv"

/* Wait until the window is through with what comes before part @p number, or tell it that this is. */
static void
await_part(const char* number) {
    char mark[32];
    DSD_SNPRINTF(mark, sizeof mark, "terminal-%s", number);
    assert(dsd_test_mark_await(g_marks, mark) == 0);
}

static void
end_part(const char* number) {
    char mark[32];
    DSD_SNPRINTF(mark, sizeof mark, "window-%s", number);
    assert(dsd_test_mark_set(g_marks, mark) == 0);
}

/* The browser with the window's system in it and nothing else. */
static void
open_window_system(void) {
    rr_panel_open_library(g_opts, g_state);
    let_it_finish();
    assert(ui_chooser_active() && ui_chooser_test_snapshot().count == 1);
    assert(strstr(ui_chooser_test_item(0), "SARA Network") != NULL);
    assert(strstr(ui_chooser_test_item(0), "Johnson Co Simulcast") != NULL);
    pick(0);
}

static void
take_picked(void* user, const char* text) {
    DSD_SNPRINTF((char*)user, DSD_TEST_PATH_MAX, "%s", text != NULL ? text : "(none)");
}

/* Go to the folder that both_programs_check.py made, which g_word has in hexadecimal. */
static void
enter_folder(void) {
    char path[DSD_TEST_PATH_MAX];
    const size_t n = strlen(g_word) / 2U;
    assert(n > 0U && n < sizeof path);
    for (size_t i = 0; i < n; i++) {
        const char byte[] = {g_word[2U * i], g_word[2U * i + 1U], '\0'};
        path[i] = (char)strtoul(byte, NULL, 16);
    }
    path[n] = '\0';
    managed_folder_in(path);
}

/* It uses, refreshes and takes what the window imported, and imports the same site for itself. */
static int
second_together(void) {
    enter_folder();
    await_part("1");
    terminal_begin();
    sign_in();
    open_window_system();
    expect_text(ui_chooser_test_item(0), "Use this system");
    pick(0);
    let_it_finish();
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path(WINDOW_GROUP));
    expect_file(g_opts->chan_in_file, import_path(WINDOW_CHAN));
    assert(g_opts->trunk_enable == 1);

    /* The map that the window imported with its keys. */
    static char picked[DSD_TEST_PATH_MAX]; /* static: a chooser and a prompt hold it after this returns */
    ui_csv_import_picker_open("chan", "A map", "", 1024, take_picked, picked);
    let_it_finish();
    int row = 0;
    while (ui_chooser_test_item(row) != NULL && strcmp(ui_chooser_test_item(row), "with.csv") != 0) {
        row++;
    }
    pick(row);
    let_it_finish();
    assert(strstr(picked, "bundles") != NULL && is_there(picked));
    end_part("1");

    await_part("2");
    char* renamed = recorded("trs_talkgroups_p25.xml");
    char* name = strstr(renamed, "52 FIRE DISPATCH");
    assert(name != NULL);
    DSD_MEMCPY(name, "52 FIRE RENAMED ", strlen("52 FIRE RENAMED "));
    g_talkgroups = renamed;
    start_refresh(0);
    until(RR_STEP_IDLE);
    expect_status("Refreshed SARA Network - Johnson Co...; the session reloads it if in use.");
    open_system("6673");
    import_it(RR_STEP_SYSTEM);
    leave_wizard();
    assert(import_is_there("SARA Network - Johnson Co Simulcast group.csv") == 1);
    assert(import_is_there(WINDOW_GROUP) == 1 && import_is_there(WINDOW_CHAN) == 1);
    terminal_leave();
    list_all_again();
    free(renamed);
    end_part("2");
    return 0;
}

/* A new start of it, whose session uses nothing: it deletes what the window imported. */
static int
second_together_again(void) {
    enter_folder();
    await_part("3");
    terminal_begin();
    open_window_system();
    expect_text(ui_chooser_test_item(2), "Delete imported files");
    pick(2);
    let_it_finish();
    expect_text(ui_chooser_test_title(), "Delete SARA Network - Johnson Co Simulcast from disk?");
    pick(1);
    let_it_finish();
    assert(strstr(g_status, "Deleted SARA Network") != NULL && strstr(g_status, "(2 files).") != NULL);
    assert(import_is_there(WINDOW_GROUP) == 0 && import_is_there(WINDOW_CHAN) == 0);
    terminal_leave();
    end_part("3");
    return 0;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"import", case_import},
        {"answers", case_answers},
        {"import_again", case_import_again},
        {"names", case_names},
        {"names_many", case_names_many},
        {"import_keeps", case_import_keeps},
        {"import_races", case_import_races},
        {"import_in_use", case_import_in_use},
        {"import_late_change", case_import_late_change},
        {"import_no_session", case_import_no_session},
        {"import_stopped", case_import_stopped},
        {"import_stopped_over", case_import_stopped_over},
        {"import_not_told", case_import_not_told},
        {"import_keeps_large", case_import_keeps_large},
        {"import_answered", case_import_answered},
        {"import_refused", case_import_refused},
        {"import_becomes_system", case_import_becomes_system},
        {"import_in_replay_becomes_system", case_import_in_replay_becomes_system},
        {"import_without_files", case_import_without_files},
        {"import_without_session_becomes_system", case_import_without_session_becomes_system},
        {"import_changed_before_saved", case_import_changed_before_saved},
        {"no_locks", case_no_locks},
        {"no_lists", case_no_lists},
        {"refresh", case_refresh},
        {"refresh_reloads", case_refresh_reloads},
        {"refresh_reloads_unshared", case_refresh_reloads_unshared},
        {"refresh_without_sites", case_refresh_without_sites},
        {"refresh_stays", case_refresh_stays},
        {"refresh_changed", case_refresh_changed},
        {"refresh_not_now", case_refresh_not_now},
        {"sentences", case_sentences},
        {NULL, NULL},
    };
    return k_cases;
}

static const named_case*
test_parts(void) {
    static const named_case k_parts[] = {{"hold-when-told", second_holds_when_told},
                                         {"save", second_saves},
                                         {"stop", second_stops},
                                         {"together", second_together},
                                         {"together-again", second_together_again},
                                         {NULL, NULL}};
    return k_parts;
}
