// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1024: a live config file load that does not apply holds the exit autosave (config_load_guard.h), so the exit
 * writes no config file: not the file the load refused (Config > Load offers the session's own autosave file), not the
 * one before. Refused where the file is read, by the decoder, or never run (a Quit before the drain), it holds; a later
 * load that applies, or a save that names a file, releases it. Each case starts from a reset guard and checks the files
 * byte for byte after the exit autosave (dsd_engine_cleanup()).
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <stdio.h>
#include <string.h>
#include "commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

/* A config that applies, and one the decoder refuses beside the running map (chan_csv with an enabled trunk scan). */
static const char k_applies[] = "# the operator's own comment\n[mode]\ndecode = \"dmr\"\n";
static const char k_decoder_refuses[] = "# edited\n[trunk_scan]\nenabled = true\ntargets_csv = \"targets.csv\"\n";
/* A config the loader refuses whole: a version this build does not know. */
static const char k_read_refused[] = "# edited\nversion = 99\n[mode]\ndecode = \"dmr\"\n";

static const char k_held_note[] = "; exit autosave held (see log)";

static dsd_opts g_opts;
static dsd_state g_state;
static char g_dir[DSD_TEST_PATH_MAX];

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s failed\n", tag);
        return 1;
    }
    return 0;
}

static int
write_text(const char* path, const char* text) {
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        return 1;
    }
    const size_t n = strlen(text);
    const size_t wrote = fwrite(text, 1U, n, f);
    return (fclose(f) != 0 || wrote != n) ? 1 : 0;
}

static int
file_is(const char* path, const char* text) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (!f) {
        return 0;
    }
    char got[8192];
    const size_t n = fread(got, 1U, sizeof got, f);
    (void)fclose(f);
    return n == strlen(text) && memcmp(got, text, n) == 0;
}

static void
path_in(char* out, size_t out_size, const char* name) {
    if (dsd_test_path_join(out, out_size, g_dir, name) != 0) {
        out[0] = '\0';
    }
}

/* A session with autosave on @p target, a running map a trunk scan config refuses, and a reset guard. */
static void
session_begin(const char* target) {
    DSD_MEMSET(&g_opts, 0, sizeof g_opts);
    DSD_MEMSET(&g_state, 0, sizeof g_state);
    initOpts(&g_opts);
    initState(&g_state);
    g_opts.audio_in_type = AUDIO_IN_NULL;
    g_opts.audio_out_type = 9;
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "loaded_map.csv");
    dsd_app_frontend_runtime_start(&g_opts, &g_state);
    dsd_config_load_guard_reset();
    g_state.config_autosave_enabled = 1;
    DSD_SNPRINTF(g_state.config_autosave_path, sizeof g_state.config_autosave_path, "%s", target);
}

/* The session ends: the exit autosave runs (as at a run's end that processed its input). */
static void
session_end(void) {
    dsd_engine_cleanup(&g_opts, &g_state);
    dsd_exitflag_store(0);
    dsd_app_frontend_runtime_stop();
    freeState(&g_state);
}

static int
ends_with(const char* text, const char* tail) {
    const size_t n = strlen(text);
    const size_t m = strlen(tail);
    return n >= m && strcmp(text + n - m, tail) == 0;
}

/* The decoder refuses a reload of the session's own autosave file, as edited: the file stays as edited. */
static int
test_decoder_refused_reload(void) {
    char session[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    int rc = write_text(session, k_decoder_refuses);
    session_begin(session);
    rc |= expect_true("decoder refusal: queued", dsd_app_config_load_submit(session) == 0);
    rc |= expect_true("decoder refusal: drained", dsd_app_drain_cmds(&g_opts, &g_state) == 1);
    rc |=
        expect_true("decoder refusal: the reason, then the hold",
                    strncmp(g_state.ui_msg, "Config not applied: ", 20) == 0 && ends_with(g_state.ui_msg, k_held_note));
    rc |= expect_true("decoder refusal: held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("decoder refusal: the edited file is left byte for byte", file_is(session, k_decoder_refuses));
    (void)remove(session);
    return rc;
}

/* The loader refuses the reload (never reaching the decoder): the file stays as edited. */
static int
test_read_refused_reload(void) {
    char session[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    int rc = write_text(session, k_read_refused);
    session_begin(session);
    rc |= expect_true("read refusal: not submitted", dsd_app_config_load_submit(session) != 0);
    rc |= expect_true("read refusal: nothing reaches the decoder", dsd_app_drain_cmds(&g_opts, &g_state) == 0);
    rc |= expect_true("read refusal: held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("read refusal: the edited file is left byte for byte", file_is(session, k_read_refused));
    (void)remove(session);
    return rc;
}

/* A refused load of another file holds the autosave too (the decided cost of the rule): the target stays as it was. */
static int
test_refused_other_file(void) {
    char session[DSD_TEST_PATH_MAX];
    char other[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    path_in(other, sizeof other, "other.ini");
    int rc = write_text(session, k_applies) | write_text(other, k_read_refused);
    session_begin(session);
    rc |= expect_true("other file: not loaded", dsd_app_config_load_submit(other) != 0);
    session_end();
    rc |= expect_true("other file: the session's file is left", file_is(session, k_applies));
    rc |= expect_true("other file: the refused file is left", file_is(other, k_read_refused));
    (void)remove(session);
    (void)remove(other);
    return rc;
}

/* A load that applies after a refusal releases the hold: the exit writes the file that loaded. */
static int
test_refusal_then_applied_load(void) {
    char bad[DSD_TEST_PATH_MAX];
    char good[DSD_TEST_PATH_MAX];
    path_in(bad, sizeof bad, "bad.ini");
    path_in(good, sizeof good, "good.ini");
    int rc = write_text(bad, k_read_refused) | write_text(good, k_applies);
    session_begin(bad);
    rc |= expect_true("then applied: refused", dsd_app_config_load_submit(bad) != 0);
    rc |= expect_true("then applied: queued", dsd_app_config_load_submit(good) == 0);
    rc |= expect_true("then applied: drained", dsd_app_drain_cmds(&g_opts, &g_state) == 1);
    rc |= expect_true("then applied: released", !dsd_config_load_guard_held());
    rc |= expect_true("then applied: the target follows", strcmp(g_state.config_autosave_path, good) == 0);
    session_end();
    rc |= expect_true("then applied: the exit writes the file that loaded", !file_is(good, k_applies));
    rc |= expect_true("then applied: the refused file is left", file_is(bad, k_read_refused));
    (void)remove(bad);
    (void)remove(good);
    return rc;
}

/* A load still queued when the session ends (a Quit right after Config > Load) never applied: held. */
static int
test_queued_load_never_drained(void) {
    char session[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    int rc = write_text(session, k_applies);
    session_begin(session);
    rc |= expect_true("never drained: queued", dsd_app_config_load_submit(session) == 0);
    rc |= expect_true("never drained: held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("never drained: the file is left", file_is(session, k_applies));
    (void)remove(session);
    return rc;
}

/* A load that applies, queued before a later one that is refused at its read, releases nothing past its own ticket. */
static int
test_queued_success_then_read_refusal(void) {
    char good[DSD_TEST_PATH_MAX];
    char bad[DSD_TEST_PATH_MAX];
    path_in(good, sizeof good, "good.ini");
    path_in(bad, sizeof bad, "bad.ini");
    int rc = write_text(good, k_applies) | write_text(bad, k_read_refused);
    session_begin(good);
    rc |= expect_true("older success: queued", dsd_app_config_load_submit(good) == 0);
    rc |= expect_true("newer refusal: refused", dsd_app_config_load_submit(bad) != 0);
    rc |= expect_true("older success: drained", dsd_app_drain_cmds(&g_opts, &g_state) == 1);
    rc |= expect_true("newer refusal: still held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("newer refusal: the file is left", file_is(good, k_applies));
    (void)remove(good);
    (void)remove(bad);
    return rc;
}

/* Load profile: a file whose profiles do not read, and a profile gone since it was listed, hold the autosave. */
static int
test_profile_refusals(void) {
    char session[DSD_TEST_PATH_MAX];
    char missing[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    path_in(missing, sizeof missing, "missing.ini");
    int rc = write_text(session, k_applies);
    session_begin(session);
    const char* names[4];
    char names_buf[256];
    rc |= expect_true("profile list: none in the file, nothing held",
                      dsd_app_config_list_profiles(session, names, names_buf, sizeof names_buf, 4) == 0
                          && !dsd_config_load_guard_held());
    rc |= expect_true("profile list: a file that does not read",
                      dsd_app_config_list_profiles(missing, names, names_buf, sizeof names_buf, 4) < 0);
    rc |= expect_true("profile list: held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("profile list: the file is left", file_is(session, k_applies));

    session_begin(session);
    rc |= expect_true("profile gone: not loaded", dsd_app_config_load_profile_submit(session, "gone") != 0);
    rc |= expect_true("profile gone: held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("profile gone: the file is left", file_is(session, k_applies));
    (void)remove(session);
    return rc;
}

/* A save that names the autosave target (Save as) releases the hold; Save current does not. */
static int
test_saves_after_a_refusal(void) {
    char bad[DSD_TEST_PATH_MAX];
    char saved[DSD_TEST_PATH_MAX];
    path_in(bad, sizeof bad, "bad.ini");
    path_in(saved, sizeof saved, "saved.ini");
    int rc = write_text(bad, k_read_refused);
    session_begin(bad);
    rc |= expect_true("saves: refused", dsd_app_config_load_submit(bad) != 0);
    rc |= expect_true("save current: written", dsd_app_config_save(saved, &g_opts, &g_state, 0) == 0);
    (void)dsd_app_drain_cmds(&g_opts, &g_state);
    rc |= expect_true("save current: still held", dsd_config_load_guard_held());
    rc |= expect_true("save as: written and named", dsd_app_config_save(saved, &g_opts, &g_state, 1) == 0);
    rc |= expect_true("save as: drained", dsd_app_drain_cmds(&g_opts, &g_state) == 1);
    rc |= expect_true("save as: released", !dsd_config_load_guard_held());
    rc |= expect_true("save as: the target", strcmp(g_state.config_autosave_path, saved) == 0);
    rc |= write_text(saved, k_applies);
    session_end();
    rc |= expect_true("save as: the exit writes the file it named", !file_is(saved, k_applies));
    rc |= expect_true("save as: the refused file is left", file_is(bad, k_read_refused));
    (void)remove(bad);
    (void)remove(saved);
    return rc;
}

/* A loaded file's apply submitted without a ticket (dsd_app_command_load_config() called directly) takes one. */
static int
test_public_load_without_a_ticket(void) {
    char session[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    int rc = write_text(session, k_decoder_refuses);
    session_begin(session);
    static dsd_app_config_load_payload load;
    DSD_MEMSET(&load, 0, sizeof load);
    rc |= expect_true("no ticket: read", dsd_user_config_load(session, &load.config) == 0);
    load.autosave.autosave_enabled = 1;
    DSD_SNPRINTF(load.autosave.path, sizeof load.autosave.path, "%s", session);
    rc |= expect_true("no ticket: queued", dsd_app_command_load_config(&load) > 0);
    rc |= expect_true("no ticket: held while queued", dsd_config_load_guard_held());
    rc |= expect_true("no ticket: drained", dsd_app_drain_cmds(&g_opts, &g_state) == 1);
    rc |= expect_true("no ticket: refused, still held", dsd_config_load_guard_held());
    session_end();
    rc |= expect_true("no ticket: the file is left", file_is(session, k_decoder_refuses));
    (void)remove(session);
    return rc;
}

/* A config apply has two shapes; a payload of another size is refused whole, not applied as a bare config. */
static int
test_config_apply_payload_sizes(void) {
    char session[DSD_TEST_PATH_MAX];
    path_in(session, sizeof session, "session.ini");
    session_begin(session);
    const int mode_before = dsd_infer_decode_mode_preset(&g_opts);

    /* A config with bytes after it: the size of neither shape. */
    static struct {
        dsdneoUserConfig config;
        unsigned char extra[16];
    } payload;

    DSD_MEMSET(&payload, 0, sizeof payload);
    dsdneoUserConfig* cfg = &payload.config;
    dsd_user_config_init(cfg);
    cfg->has_mode = 1;
    cfg->decode_mode = mode_before == DSDCFG_MODE_P25P1 ? DSDCFG_MODE_DMR : DSDCFG_MODE_P25P1;
    int rc =
        expect_true("odd size: queued", dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &payload, sizeof payload) > 0);
    (void)dsd_app_drain_cmds(&g_opts, &g_state);
    rc |= expect_true("odd size: not applied", dsd_infer_decode_mode_preset(&g_opts) == mode_before);
    rc |= expect_true("bare size: queued", dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, cfg, sizeof *cfg) > 0);
    (void)dsd_app_drain_cmds(&g_opts, &g_state);
    rc |= expect_true("bare size: applied", dsd_infer_decode_mode_preset(&g_opts) == (int)cfg->decode_mode);
    rc |= expect_true("bare size: no ticket, nothing held", !dsd_config_load_guard_held());
    session_end();
    (void)remove(session);
    return rc;
}

int
main(void) {
    if (!dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsdneo_load_guard")) {
        DSD_FPRINTF(stderr, "FAIL: temp dir\n");
        return 1;
    }
    int rc = 0;
    rc |= test_decoder_refused_reload();
    rc |= test_read_refused_reload();
    rc |= test_refused_other_file();
    rc |= test_refusal_then_applied_load();
    rc |= test_queued_load_never_drained();
    rc |= test_queued_success_then_read_refusal();
    rc |= test_profile_refusals();
    rc |= test_saves_after_a_refusal();
    rc |= test_public_load_without_a_ticket();
    rc |= test_config_apply_payload_sizes();
    (void)dsd_test_rmdir(g_dir);
    if (rc == 0) {
        printf("CONFIG_LOAD_GUARD: OK\n");
    }
    return rc;
}
