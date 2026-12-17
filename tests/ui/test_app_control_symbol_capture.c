// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1023: a symbol capture that cannot be written. The opener reports its failure itself, once, and leaves the
 * capture off. Save (SYMCAP_SAVE) and the hourly rotation fail without a success event, keep the capture closed last
 * for Replay last and never truncate an automatic capture that already has their name; a manual capture that replaces
 * an automatic one is never rotated away. Driven through the real command queue, built in with its test hooks, on the
 * test decode clock that names the automatic captures.
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_capture_test_support.h"
#include "test_support.h"

/* 2026-01-01T00:00:00Z: where the test clock starts, so each automatic capture's name is known in advance. */
#define T0_S ((time_t)1767225600)

static int
expect_true(const char* what, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        return 1;
    }
    return 0;
}

static int
expect_int(const char* what, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got %lld, want %lld\n", what, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* what, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: got \"%s\", want \"%s\"\n", what, got, want);
        return 1;
    }
    return 0;
}

/* Error lines about a symbol capture, counted through the log tap. */
static int g_capture_errors;

static void
count_log_lines(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text != NULL && strstr(text, "symbol capture") != NULL) {
        g_capture_errors++;
    }
}

/* The test seam's flush and close: each fails while its flag is set, the close after closing the stream for real. */
static int g_fail_flush;
static int g_fail_close;

static int
seam_flush(FILE* fp) {
    const int rc = fflush(fp);
    return g_fail_flush ? EOF : rc;
}

static int
seam_close(FILE* fp) {
    const int rc = fclose(fp);
    return g_fail_close ? EOF : rc;
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    dsd_test_temp_cwd cwd;
} rig;

static void
set_clock(time_t t) {
    dsd_decode_clock_test_set_ns((uint64_t)t * 1000000000ULL);
}

static int
rig_open(rig* r, const char* prefix) {
    DSD_MEMSET(r, 0, sizeof(*r));
    if (dsd_test_temp_cwd_enter(&r->cwd, prefix) != 0) {
        DSD_FPRINTF(stderr, "FAIL: temp directory for %s\n", prefix);
        return 1;
    }
    r->opts = (dsd_opts*)calloc(1, sizeof(*r->opts));
    r->state = (dsd_state*)calloc(1, sizeof(*r->state));
    if (!r->opts || !r->state) {
        DSD_FPRINTF(stderr, "FAIL: allocation for %s\n", prefix);
        free(r->opts);
        free(r->state);
        (void)dsd_test_temp_cwd_leave(&r->cwd);
        return 1;
    }
    initOpts(r->opts);
    initState(r->state);
    dsd_decode_clock_use_test((uint64_t)T0_S * 1000000000ULL);
    dsd_app_frontend_runtime_start(r->opts, r->state);
    dsd_symbol_capture_test_set_io(seam_flush, seam_close);
    g_fail_flush = 0;
    g_fail_close = 0;
    g_capture_errors = 0;
    return 0;
}

static int
remove_file_cb(const char* name, void* user) {
    (void)user;
    (void)remove(name);
    return 0;
}

static int
rig_close(rig* r) {
    dsd_app_frontend_runtime_stop();
    g_fail_close = 0;
    if (r->opts) {
        closeSymbolOutFile(r->opts, r->state);
    }
    dsd_symbol_capture_test_set_io(NULL, NULL);
    if (r->state) {
        freeState(r->state);
    }
    free(r->state);
    free(r->opts);
    dsd_decode_clock_use_system();
    (void)dsd_dir_list(".", remove_file_cb, NULL);
    return expect_int("temp directory removed", dsd_test_temp_cwd_leave(&r->cwd), 0);
}

static int
drain(rig* r) {
    return dsd_app_drain_cmds(r->opts, r->state);
}

static void
submit_save(void) {
    (void)dsd_app_command_submit(DSD_APP_CMD_SYMCAP_SAVE, NULL, 0);
}

static void
submit_open(const char* path) {
    (void)dsd_app_command_submit(DSD_APP_CMD_SYMCAP_OPEN, path, strlen(path) + 1);
}

/* The name Save and the rotation give a capture started at @p t. */
static void
auto_name(time_t t, char* out, size_t out_size) {
    char timestr[7];
    char datestr[9];
    (void)dsd_format_local_datetime(t, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(t, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
    DSD_SNPRINTF(out, out_size, "%s_%s_dibit_capture.bin", datestr, timestr);
}

/* Events in slot 0's history that hold @p text. */
static int
history_count(const dsd_state* state, const char* text) {
    int n = 0;
    if (state->event_history_s == NULL) {
        return 0;
    }
    for (int i = 0; i < DSD_EVENT_HISTORY_LEN; i++) {
        if (strstr(state->event_history_s[0].Event_History_Items[i].event_string, text) != NULL) {
            n++;
        }
    }
    return n;
}

static int
write_file(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(text);
    const int ok = fwrite(text, 1, len, fp) == len;
    return (fclose(fp) == 0 && ok) ? 0 : -1;
}

/* The size of @p path, or -1 when it cannot be read; @p head (if not NULL) receives its first bytes, NUL-terminated. */
static long
read_file(const char* path, char* head, size_t head_size) {
    FILE* fp = dsd_fopen_private(path, "rb");
    if (!fp) {
        return -1;
    }
    char buf[256];
    const size_t got = fread(buf, 1, sizeof buf, fp);
    (void)fclose(fp);
    if (head != NULL && head_size > 0) {
        const size_t n = got < head_size - 1 ? got : head_size - 1;
        DSD_MEMCPY(head, buf, n);
        head[n] = '\0';
    }
    return (long)got;
}

/* A manual capture whose folder does not exist: off, the capture closed last kept, one error line. */
static int
test_manual_open_failure_is_reported_once(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_open_fail") != 0) {
        return 1;
    }
    int rc = 0;
    DSD_SNPRINTF(r.opts->symbol_capture_last, sizeof r.opts->symbol_capture_last, "%s", "earlier.bin");
    DSD_SNPRINTF(r.opts->symbol_out_file, sizeof r.opts->symbol_out_file, "%s", "missing_dir/x.bin");
    rc |= expect_int("open failure: -1", openSymbolOutFile(r.opts, r.state), -1);
    rc |= expect_true("open failure: no handle", r.opts->symbol_out_f == NULL);
    rc |= expect_int("open failure: one error line", g_capture_errors, 1);
    rc |= expect_str("open failure: Replay last kept", r.opts->symbol_capture_last, "earlier.bin");
    rc |= expect_str("open failure: nothing named open", r.opts->symbol_out_open_path, "");
    rc |= rig_close(&r);
    return rc;
}

/* Save under a name an earlier capture holds (B5, B6): it fails, the earlier file is untouched, the manual capture it
   closed is Replay last, and a later manual capture opens and is never rotated. */
static int
test_save_never_truncates_a_capture_of_the_same_name(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_save_clash") != 0) {
        return 1;
    }
    int rc = 0;
    char name[64];
    auto_name(T0_S, name, sizeof name);
    rc |= expect_int("clash: earlier capture written", write_file(name, "OLD"), 0);
    submit_open("prev.bin");
    rc |= expect_int("clash: manual capture drained", drain(&r), 1);
    rc |= expect_true("clash: manual capture open", r.opts->symbol_out_f != NULL);

    g_capture_errors = 0;
    submit_save();
    rc |= expect_int("clash: save drained", drain(&r), 1);
    rc |= expect_true("clash: save failed", dsd_app_command_test_last_failed() == 1);
    rc |= expect_true("clash: capture off", r.opts->symbol_out_f == NULL);
    rc |= expect_int("clash: automatic mode not armed", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_str("clash: Replay last is the capture closed", r.opts->symbol_capture_last, "prev.bin");
    char head[16];
    rc |= expect_int("clash: earlier file size kept", read_file(name, head, sizeof head), 3);
    rc |= expect_str("clash: earlier file kept", head, "OLD");
    rc |= expect_int("clash: no Started event", history_count(r.state, "Capture File Started"), 0);
    rc |= expect_true("clash: failure toast", strstr(r.state->ui_msg, "Failed") != NULL);
    rc |= expect_int("clash: one error line", g_capture_errors, 1);

    submit_open("manual.bin");
    rc |= expect_int("clash: later manual capture drained", drain(&r), 1);
    rc |= expect_true("clash: later manual capture completed", dsd_app_command_test_last_completed() == 1);
    rc |= expect_true("clash: later manual capture open", r.opts->symbol_out_f != NULL);
    rc |= expect_int("clash: later manual capture not automatic", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_str("clash: the failed save is no Replay last", r.opts->symbol_capture_last, "prev.bin");
    set_clock(T0_S + 4000);
    rotate_symbol_out_file(r.opts, r.state);
    rc |= expect_str("clash: the manual capture is not rotated", r.opts->symbol_out_file, "manual.bin");
    rc |= expect_true("clash: the manual capture stays open", r.opts->symbol_out_f != NULL);
    rc |= rig_close(&r);
    return rc;
}

/* Save twice in one second (B6): the second has the first's name, so it fails and the first capture keeps its data. */
static int
test_second_save_in_one_second_keeps_the_first(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_same_second") != 0) {
        return 1;
    }
    int rc = 0;
    char name[64];
    auto_name(T0_S, name, sizeof name);
    submit_save();
    rc |= expect_int("same second: first save drained", drain(&r), 1);
    rc |= expect_true("same second: first save completed", dsd_app_command_test_last_completed() == 1);
    rc |= expect_true("same second: first capture open", r.opts->symbol_out_f != NULL);
    rc |= expect_str("same second: first capture named", r.opts->symbol_out_file, name);
    rc |= expect_int("same second: automatic mode armed", r.opts->symbol_out_file_is_auto, 1);
    rc |= expect_int("same second: creation time", (long long)r.opts->symbol_out_file_creation_time, (long long)T0_S);
    rc |= expect_int("same second: Started event", history_count(r.state, "Capture File Started"), 1);
    if (r.opts->symbol_out_f != NULL) {
        rc |= expect_true("same second: data written", fputc('D', r.opts->symbol_out_f) != EOF);
    }

    submit_save();
    rc |= expect_int("same second: second save drained", drain(&r), 1);
    rc |= expect_true("same second: second save failed", dsd_app_command_test_last_failed() == 1);
    rc |= expect_true("same second: capture off", r.opts->symbol_out_f == NULL);
    rc |= expect_int("same second: automatic mode off", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_int("same second: first capture keeps its data", read_file(name, NULL, 0), 17);
    rc |= expect_str("same second: Replay last is the first capture", r.opts->symbol_capture_last, name);
    rc |= expect_int("same second: no second Started event", history_count(r.state, "Capture File Started"), 1);
    rc |= expect_int("same second: one error line", g_capture_errors, 1);
    rc |= rig_close(&r);
    return rc;
}

/* The hourly rotation opens the next capture and says so. */
static int
test_rotation_opens_the_next_capture(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_rotate") != 0) {
        return 1;
    }
    int rc = 0;
    char first[64];
    char next[64];
    auto_name(T0_S, first, sizeof first);
    auto_name(T0_S + 3600, next, sizeof next);
    submit_save();
    rc |= expect_int("rotation: save drained", drain(&r), 1);
    set_clock(T0_S + 3600);
    rotate_symbol_out_file(r.opts, r.state);
    rc |= expect_true("rotation: next capture open", r.opts->symbol_out_f != NULL);
    rc |= expect_str("rotation: next capture named", r.opts->symbol_out_file, next);
    rc |= expect_int("rotation: still automatic", r.opts->symbol_out_file_is_auto, 1);
    rc |= expect_int("rotation: creation time", (long long)r.opts->symbol_out_file_creation_time,
                     (long long)(T0_S + 3600));
    rc |= expect_str("rotation: Replay last is the first capture", r.opts->symbol_capture_last, first);
    rc |= expect_int("rotation: Rotated event", history_count(r.state, "Capture File Rotated"), 1);
    rc |= expect_int("rotation: no error line", g_capture_errors, 0);
    rc |= rig_close(&r);
    return rc;
}

/* A rotation whose next name an earlier file holds (B6): no Rotated event, a failure toast, automatic rotation over,
   the earlier file untouched and the capture rotated out is Replay last. */
static int
test_rotation_that_cannot_open_stops_and_says_so(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_rotate_fail") != 0) {
        return 1;
    }
    int rc = 0;
    char first[64];
    char next[64];
    auto_name(T0_S, first, sizeof first);
    auto_name(T0_S + 3600, next, sizeof next);
    rc |= expect_int("rotation clash: earlier file written", write_file(next, "OLD"), 0);
    submit_save();
    rc |= expect_int("rotation clash: save drained", drain(&r), 1);
    rc |= expect_true("rotation clash: capture open", r.opts->symbol_out_f != NULL);
    r.state->ui_msg[0] = '\0';
    set_clock(T0_S + 3600);
    rotate_symbol_out_file(r.opts, r.state);
    rc |= expect_true("rotation clash: capture off", r.opts->symbol_out_f == NULL);
    rc |= expect_int("rotation clash: automatic mode off", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_int("rotation clash: no Rotated event", history_count(r.state, "Capture File Rotated"), 0);
    rc |= expect_true("rotation clash: failure toast", strstr(r.state->ui_msg, "Failed") != NULL);
    rc |= expect_str("rotation clash: Replay last is the capture rotated out", r.opts->symbol_capture_last, first);
    char head[16];
    rc |= expect_int("rotation clash: earlier file size kept", read_file(next, head, sizeof head), 3);
    rc |= expect_str("rotation clash: earlier file kept", head, "OLD");
    rc |= expect_int("rotation clash: one error line", g_capture_errors, 1);
    rc |= rig_close(&r);
    return rc;
}

/* A manual capture that replaces an automatic one (B14) leaves automatic mode, so the rotation deadline passes it by. */
static int
test_manual_capture_replacing_an_automatic_one_is_not_rotated(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_auto_to_manual") != 0) {
        return 1;
    }
    int rc = 0;
    submit_save();
    rc |= expect_int("auto to manual: save drained", drain(&r), 1);
    rc |= expect_int("auto to manual: automatic", r.opts->symbol_out_file_is_auto, 1);
    submit_open("mine.bin");
    rc |= expect_int("auto to manual: open drained", drain(&r), 1);
    rc |= expect_true("auto to manual: manual capture open", r.opts->symbol_out_f != NULL);
    rc |= expect_int("auto to manual: automatic mode off", r.opts->symbol_out_file_is_auto, 0);
    set_clock(T0_S + 4000);
    rotate_symbol_out_file(r.opts, r.state);
    rc |= expect_str("auto to manual: the manual capture is not rotated", r.opts->symbol_out_file, "mine.bin");
    rc |= expect_true("auto to manual: the manual capture stays open", r.opts->symbol_out_f != NULL);
    rc |= expect_int("auto to manual: no Rotated event", history_count(r.state, "Capture File Rotated"), 0);
    rc |= rig_close(&r);
    return rc;
}

/* A header the file does not take (B1; the flush fails, as on a full disk): -1, no handle, one error line, and the
   capture that failed never becomes Replay last, not even when a later capture replaces it. */
static int
test_header_flush_failure_is_reported_once(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_flush_fail") != 0) {
        return 1;
    }
    int rc = 0;
    DSD_SNPRINTF(r.opts->symbol_capture_last, sizeof r.opts->symbol_capture_last, "%s", "earlier.bin");
    DSD_SNPRINTF(r.opts->symbol_out_file, sizeof r.opts->symbol_out_file, "%s", "full.bin");
    g_fail_flush = 1;
    rc |= expect_int("flush failure: -1", openSymbolOutFile(r.opts, r.state), -1);
    g_fail_flush = 0;
    rc |= expect_true("flush failure: no handle", r.opts->symbol_out_f == NULL);
    rc |= expect_int("flush failure: one error line", g_capture_errors, 1);
    rc |= expect_str("flush failure: nothing named open", r.opts->symbol_out_open_path, "");
    rc |= expect_str("flush failure: Replay last kept", r.opts->symbol_capture_last, "earlier.bin");
    DSD_SNPRINTF(r.opts->symbol_out_file, sizeof r.opts->symbol_out_file, "%s", "next.bin");
    rc |= expect_int("flush failure: a later capture opens", openSymbolOutFile(r.opts, r.state), 0);
    rc |= expect_str("flush failure: still no Replay last of it", r.opts->symbol_capture_last, "earlier.bin");
    rc |= expect_int("flush failure: no more error lines", g_capture_errors, 1);
    rc |= rig_close(&r);
    return rc;
}

/* A close that fails (B1): logged once, and the capture is no Replay last. */
static int
test_close_failure_is_no_replay_last(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_close_fail") != 0) {
        return 1;
    }
    int rc = 0;
    DSD_SNPRINTF(r.opts->symbol_capture_last, sizeof r.opts->symbol_capture_last, "%s", "earlier.bin");
    DSD_SNPRINTF(r.opts->symbol_out_file, sizeof r.opts->symbol_out_file, "%s", "cap.bin");
    rc |= expect_int("close failure: opens", openSymbolOutFile(r.opts, r.state), 0);
    g_fail_close = 1;
    closeSymbolOutFile(r.opts, r.state);
    g_fail_close = 0;
    rc |= expect_true("close failure: no handle", r.opts->symbol_out_f == NULL);
    rc |= expect_str("close failure: Replay last kept", r.opts->symbol_capture_last, "earlier.bin");
    rc |= expect_int("close failure: one error line", g_capture_errors, 1);

    rc |= expect_int("clean close: opens", openSymbolOutFile(r.opts, r.state), 0);
    closeSymbolOutFile(r.opts, r.state);
    rc |= expect_str("clean close: Replay last", r.opts->symbol_capture_last, "cap.bin");
    rc |= expect_int("clean close: no error line", g_capture_errors, 1);
    rc |= rig_close(&r);
    return rc;
}

/* Save whose header fails (B5): the command fails with no Started event or automatic mode, the manual capture it closed
   is Replay last, and a later manual capture opens as one. */
static int
test_save_that_cannot_write_fails(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_save_flush") != 0) {
        return 1;
    }
    int rc = 0;
    submit_open("prev.bin");
    rc |= expect_int("save flush: manual capture drained", drain(&r), 1);
    g_capture_errors = 0;
    g_fail_flush = 1;
    submit_save();
    rc |= expect_int("save flush: save drained", drain(&r), 1);
    g_fail_flush = 0;
    rc |= expect_true("save flush: save failed", dsd_app_command_test_last_failed() == 1);
    rc |= expect_true("save flush: capture off", r.opts->symbol_out_f == NULL);
    rc |= expect_int("save flush: automatic mode not armed", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_str("save flush: Replay last is the capture closed", r.opts->symbol_capture_last, "prev.bin");
    rc |= expect_int("save flush: no Started event", history_count(r.state, "Capture File Started"), 0);
    rc |= expect_true("save flush: failure toast", strstr(r.state->ui_msg, "Failed: Symbol capture") != NULL);
    rc |= expect_int("save flush: one error line", g_capture_errors, 1);
    char name[64];
    auto_name(T0_S, name, sizeof name);
    rc |= expect_int("save flush: the file it created is removed", read_file(name, NULL, 0), -1);

    submit_open("manual.bin");
    rc |= expect_int("save flush: later manual capture drained", drain(&r), 1);
    rc |= expect_true("save flush: later manual capture completed", dsd_app_command_test_last_completed() == 1);
    rc |= expect_true("save flush: later manual capture open", r.opts->symbol_out_f != NULL);
    rc |= expect_int("save flush: later manual capture not automatic", r.opts->symbol_out_file_is_auto, 0);
    rc |= expect_str("save flush: Replay last unchanged", r.opts->symbol_capture_last, "prev.bin");
    rc |= rig_close(&r);
    return rc;
}

/* Open a capture whose folder does not exist (SYMCAP_OPEN): the command fails with its toast and the opener's one error
   line. */
static int
test_open_command_failure_keeps_its_toast(void) {
    rig r;
    if (rig_open(&r, "dsdneo_symcap_open_cmd") != 0) {
        return 1;
    }
    int rc = 0;
    submit_open("missing_dir/x.bin");
    rc |= expect_int("open command: drained", drain(&r), 1);
    rc |= expect_true("open command: failed", dsd_app_command_test_last_failed() == 1);
    rc |= expect_true("open command: no handle", r.opts->symbol_out_f == NULL);
    rc |= expect_true("open command: failure toast",
                      strstr(r.state->ui_msg, "Failed: Symbol capture open -> missing_dir/x.bin") != NULL);
    rc |= expect_int("open command: one error line", g_capture_errors, 1);
    rc |= rig_close(&r);
    return rc;
}

int
main(void) {
    dsd_neo_log_set_tap(count_log_lines, NULL);
    int rc = 0;
    rc |= test_manual_open_failure_is_reported_once();
    rc |= test_save_never_truncates_a_capture_of_the_same_name();
    rc |= test_second_save_in_one_second_keeps_the_first();
    rc |= test_rotation_opens_the_next_capture();
    rc |= test_rotation_that_cannot_open_stops_and_says_so();
    rc |= test_manual_capture_replacing_an_automatic_one_is_not_rotated();
    rc |= test_header_flush_failure_is_reported_once();
    rc |= test_close_failure_is_no_replay_last();
    rc |= test_save_that_cannot_write_fails();
    rc |= test_open_command_failure_keeps_its_toast();
    return rc;
}
