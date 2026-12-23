// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The DMR vendor key options -5 -! -@ -9 -A -2 -S end to end (issue #1037 B1): through dsd_parse_args() and the
 * bootstrap, a value is loaded whole (flag and material) or the line is refused before anything runs, with one
 * value-free diagnostic. A refused line leaves a key loaded before it as it was; a checked loader's refusal writes
 * nothing; -2 keeps its key apart from the Hytera key and the talkgroup autoload's; and a Retevis AP key whose schedule
 * cannot be allocated stops the start. This executable compiles crypt-rc2.c with its allocation seam
 * (rc2_test_hooks.h), so every RC2 symbol comes from that copy.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "rc2_test_hooks.h"
#include "test_env.h"
#include "test_support.h"

#define ARGS_MAX      10

/* Synthetic keys. The EP and AP values are the crypto tests' vector key, whose frame outputs are known. */
#define KEY_EP_RUNS   "736B9A9C5645288B 243AD5CB8701EF8A"
#define KEY_EP_ONE    "736B9A9C5645288B243AD5CB8701EF8A"
#define KEY_EP_EIGHTS "736B9A9C 5645288B 243AD5CB 8701EF8A"
#define KEY_EP_ZERO   "00000000000000000000000000000000"
#define KEY_B_RUNS    "1111222233334444 5555666677778888"
#define EP_MSG        "must be 32 hex digits (spaces and 0x allowed)"
#define AP_MSG        "must be 32 or 64 hex digits"
#define KW_MSG        "must be a whole number from 0 to 32767"
#define HEX16_MSG     "must be a hex value from 0 to FFFF"

static const char k_ep_vector[] = "1011001001101010000010100100011111101111000001100";
static const char k_ap128_vector[] = "1001100011110001111101001011001100111110001000101";

static int g_failures = 0;

static void
check(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

static void
load_voice_frame(char frame[49]) {
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
}

static int
frame_is(const char frame[49], const char* want) {
    for (int i = 0; i < 49; i++) {
        if ((frame[i] & 1) != want[i] - '0') {
            return 0;
        }
    }
    return 1;
}

/* Whether the EP (or, @p ap, the PC4) keystream loaded now turns the test frame into @p want. */
static int
vendor_frame_is(const dsd_state* state, int ap, const char* want) {
    char frame[49];
    load_voice_frame(frame);
    const int applied = ap ? tyt_ap_pc4_apply_frame49(state, frame) : tyt_ep_aes_apply_frame49(state, frame);
    return applied == 1 && frame_is(frame, want);
}

static int
read_file(const char* path, char* out, size_t out_size) {
    out[0] = '\0';
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    const size_t n = fread(out, 1, out_size - 1U, fp);
    const int failed = ferror(fp);
    fclose(fp);
    out[n] = '\0';
    return failed ? -1 : 0;
}

/* One run of the parser or the bootstrap on a session, with both streams captured. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int rc;
    int exit_rc;
    char out[65536];
    char err[8192];
} run_t;

static run_t*
run_open(void) {
    run_t* run = (run_t*)calloc(1, sizeof *run);
    if (run == NULL) {
        return NULL;
    }
    run->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    run->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (run->opts == NULL || run->state == NULL) {
        free(run->opts);
        free(run->state);
        free(run);
        return NULL;
    }
    initOpts(run->opts);
    initState(run->state);
    return run;
}

static void
run_close(run_t* run) {
    if (run != NULL) {
        freeState(run->state);
        free(run->opts);
        free(run->state);
        free(run);
    }
}

/* dsd_parse_args() (@p boot 0) or dsd_runtime_bootstrap() of @p args (program name added) on @p run's session. */
static int
run_args(run_t* run, const char* const* args, int boot) {
    static char storage[ARGS_MAX][DSD_TEST_PATH_MAX];
    char* argv[ARGS_MAX + 2] = {NULL};
    DSD_SNPRINTF(storage[0], sizeof storage[0], "%s", "dsd-neo");
    argv[0] = storage[0];
    int argc = 1;
    for (; argc < ARGS_MAX && args[argc - 1] != NULL; argc++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[argc - 1]);
        argv[argc] = storage[argc];
    }
    char out_path[DSD_TEST_PATH_MAX];
    const int out_fd = dsd_test_mkstemp(out_path, sizeof out_path, "core_vendor_keys_out");
    if (out_fd < 0) {
        return -1;
    }
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "core_vendor_keys") != 0) {
        dsd_close(out_fd);
        (void)dsd_remove_file(out_path);
        return -1;
    }
    (void)fflush(stdout);
    const int saved_out = dsd_dup(DSD_STDOUT_FILENO);
    (void)dsd_dup2(out_fd, DSD_STDOUT_FILENO);
    dsd_close(out_fd);
    int argc_effective = 0;
    run->exit_rc = -1;
    run->rc = boot ? dsd_runtime_bootstrap(argc, argv, run->opts, run->state, &argc_effective, &run->exit_rc)
                   : dsd_parse_args(argc, argv, run->opts, run->state, &argc_effective, &run->exit_rc);
    (void)fflush(stdout);
    if (saved_out >= 0) {
        (void)dsd_dup2(saved_out, DSD_STDOUT_FILENO);
        dsd_close(saved_out);
    }
    const int end_rc = dsd_test_capture_stderr_end(&cap);
    const int read_rc = dsd_test_capture_stderr_read(&cap, run->err, sizeof run->err);
    const int out_rc = read_file(out_path, run->out, sizeof run->out);
    (void)dsd_remove_file(out_path);
    return (end_rc == 0 && read_rc == 0 && out_rc == 0) ? 0 : -1;
}

/* What a refused parse (index 0) and a refused bootstrap (1) return. */
static const int k_refused_rc[2] = {DSD_PARSE_ERROR, DSD_BOOTSTRAP_ERROR};

/* A refused parse or bootstrap: exit code 1, stderr exactly @p want and a newline, nothing on stdout, no notice, no
   load and nothing of the value (@p hidden). */
static int
refused_alone(const run_t* run, int boot, const char* want, const char* hidden) {
    char line[256];
    DSD_SNPRINTF(line, sizeof line, "%s\n", want);
    const int ok = run->rc == k_refused_rc[boot != 0] && run->exit_rc == 1 && strcmp(run->err, line) == 0
                   && run->out[0] == '\0' && (hidden == NULL || strstr(run->err, hidden) == NULL);
    if (!ok) {
        DSD_FPRINTF(stderr, "  want \"%s\": rc %d exit %d\n  stderr: %s\n  stdout: %.200s\n", want, run->rc,
                    run->exit_rc, run->err, run->out);
    }
    return ok;
}

/* The flags of every vendor key. */
static int
no_vendor_key(const dsd_state* s) {
    return s->tyt_ep == 0 && s->tyt_ap == 0 && s->retevis_ap == 0 && s->rc2_context == NULL && s->ken_sc == 0
           && s->any_bp == 0 && s->tyt_bp == 0 && s->straight_ks == 0;
}

/* Whether @p a and @p b hold the same vendor keys: every flag and field a vendor loader writes, both keystream arrays
   whole and both counters (the EP and PC4 keystreams are process-wide; callers compare their frames). */
static int
vendor_state_same(const dsd_state* a, const dsd_state* b) {
    return memcmp(a->static_ks_bits, b->static_ks_bits, sizeof a->static_ks_bits) == 0
           && a->static_ks_counter[0] == b->static_ks_counter[0] && a->static_ks_counter[1] == b->static_ks_counter[1]
           && a->tyt_ep == b->tyt_ep && a->tyt_ap == b->tyt_ap && a->retevis_ap == b->retevis_ap
           && a->rc2_context == b->rc2_context && a->ken_sc == b->ken_sc && a->any_bp == b->any_bp
           && a->tyt_bp == b->tyt_bp && a->tyt_bp_key == b->tyt_bp_key && a->H == b->H
           && a->straight_ks == b->straight_ks && a->straight_mod == b->straight_mod
           && a->straight_frame_mode == b->straight_frame_mode && a->straight_frame_off == b->straight_frame_off
           && a->straight_frame_step == b->straight_frame_step;
}

/* The talkgroup autoload's record, field by field. */
static int
autoload_same(const dsd_state* a, const dsd_state* b) {
    return memcmp(a->dmr_tg_autoload.baseline, b->dmr_tg_autoload.baseline, sizeof a->dmr_tg_autoload.baseline) == 0
           && memcmp(a->dmr_tg_autoload.installed, b->dmr_tg_autoload.installed, sizeof a->dmr_tg_autoload.installed)
                  == 0
           && memcmp(a->dmr_tg_autoload.baseline_flags, b->dmr_tg_autoload.baseline_flags,
                     sizeof a->dmr_tg_autoload.baseline_flags)
                  == 0
           && memcmp(a->dmr_tg_autoload.installed_flags, b->dmr_tg_autoload.installed_flags,
                     sizeof a->dmr_tg_autoload.installed_flags)
                  == 0
           && a->dmr_tg_autoload.active == b->dmr_tg_autoload.active
           && a->dmr_tg_autoload.slot_tg[0] == b->dmr_tg_autoload.slot_tg[0]
           && a->dmr_tg_autoload.slot_tg[1] == b->dmr_tg_autoload.slot_tg[1]
           && memcmp(a->dmr_tg_autoload.slot_key, b->dmr_tg_autoload.slot_key, sizeof a->dmr_tg_autoload.slot_key) == 0
           && memcmp(a->dmr_tg_autoload.slot_key_flags, b->dmr_tg_autoload.slot_key_flags,
                     sizeof a->dmr_tg_autoload.slot_key_flags)
                  == 0;
}

/* A state's keystream bits, as a fresh state loads @p text with @p load (the CLI must load the same). */
typedef int (*checked_loader)(dsd_state* state, const char* input, int show_keys);

static int
same_bits_as(const dsd_state* got, checked_loader load, const char* text, size_t bits) {
    dsd_state* ref = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (ref == NULL) {
        return 0;
    }
    dsd_test_quiet_stderr quiet;
    (void)dsd_test_quiet_stderr_begin(&quiet);
    const int loaded = load(ref, text, 0);
    (void)dsd_test_quiet_stderr_end(&quiet);
    const int same = loaded == DSD_KEY_LOAD_OK && memcmp(ref->static_ks_bits[0], got->static_ks_bits[0], bits) == 0
                     && memcmp(ref->static_ks_bits[1], got->static_ks_bits[1], bits) == 0;
    free(ref);
    return same;
}

/* Each option's valid values through dsd_parse_args(): loaded (flag and material), the notice redacted, the value
   nowhere on either stream; explicit all-zero EP and -9 0 are keys. */
static void
test_valid_values_load(void) {
    static const struct {
        const char* args[4];
        const char* hidden;
    } rows[] = {
        {{"-5", KEY_EP_RUNS, NULL}, "736B9A9C"},
        {{"-5", KEY_EP_ONE, NULL}, "736B9A9C"},
        {{"-5", KEY_EP_EIGHTS, NULL}, "736B9A9C"},
        {{"-N5" KEY_EP_ONE, NULL}, "736B9A9C"},
        {{"-5", KEY_EP_ZERO, NULL}, NULL},
        {{"-!", KEY_EP_RUNS, NULL}, "736B9A9C"},
        {{"-@", KEY_EP_RUNS, NULL}, "736B9A9C"},
        {{"-9", "12345", NULL}, "12345"},
        {{"-9", "0", NULL}, NULL},
        {{"-A", "0x2345", NULL}, "2345"},
        {{"-2", "0xBEEF", NULL}, "BEEF"},
        {{"-S", "16:0909", NULL}, "0909"},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        run_t* run = run_open();
        if (run == NULL || run_args(run, rows[i].args, 0) != 0) {
            check(0, "a valid row runs");
            run_close(run);
            continue;
        }
        const dsd_state* s = run->state;
        const char* opt = rows[i].args[0];
        const char letter = opt[1] == 'N' ? opt[2] : opt[1];
        int loaded = 0;
        switch (letter) {
            case '5':
                loaded = s->tyt_ep == 1
                         && (strcmp(rows[i].args[1] ? rows[i].args[1] : "", KEY_EP_ZERO) == 0
                             || vendor_frame_is(s, 0, k_ep_vector));
                break;
            case '!': loaded = s->tyt_ap == 1 && vendor_frame_is(s, 1, k_ap128_vector); break;
            case '@': loaded = s->retevis_ap == 1 && s->rc2_context != NULL; break;
            case '9': {
                uint8_t zero[882] = {0};
                loaded = s->ken_sc == 1
                         && (strcmp(rows[i].args[1], "0") == 0
                                 ? memcmp(s->static_ks_bits[0], zero, sizeof zero) == 0
                                       && memcmp(s->static_ks_bits[1], zero, sizeof zero) == 0
                                 : same_bits_as(s, ken_dmr_scrambler_key_load_checked, rows[i].args[1], 882U));
                break;
            }
            case 'A':
                loaded = s->any_bp == 1 && same_bits_as(s, anytone_bp_key_load_checked, rows[i].args[1], 16U);
                break;
            case '2': loaded = s->tyt_bp == 1 && s->tyt_bp_key == 0xBEEFU && s->H == 0ULL; break;
            case 'S': {
                static const uint8_t want[16] = {0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1};
                loaded = s->straight_ks == 1 && s->straight_mod == 16
                         && memcmp(s->static_ks_bits[0], want, sizeof want) == 0;
                break;
            }
            default: break;
        }
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "valid row %zu (%s) loads", i, opt);
        check(run->rc == DSD_PARSE_CONTINUE && loaded, what);
        DSD_SNPRINTF(what, sizeof what, "valid row %zu (%s): the value is on neither stream", i, opt);
        check(rows[i].hidden == NULL
                  || (strstr(run->err, rows[i].hidden) == NULL && strstr(run->out, rows[i].hidden) == NULL),
              what);
        if (!(run->rc == DSD_PARSE_CONTINUE && loaded)) {
            DSD_FPRINTF(stderr, "  rc %d exit %d\n  %s\n", run->rc, run->exit_rc, run->err);
        }
        run_close(run);
    }
}

/* Each option's invalid values through dsd_parse_args(): refused, exit 1, one value-free line, nothing loaded. On main
   each of these loaded something (or nothing) and the run went on. */
static void
test_invalid_values_refused(void) {
    static const struct {
        const char* args[7];
        const char* says;
    } rows[] = {
        {{"-5", "SENTINEL", NULL}, "-5 (argument 1): " EP_MSG},
        {{"-5", "0123456789ABCDEF0123456789ABCDE", NULL}, "-5 (argument 1): " EP_MSG},
        {{"-5", "-1 -1", NULL}, "-5 (argument 1): " EP_MSG},
        {{"-5", KEY_EP_RUNS " SENTINEL", NULL}, "-5 (argument 1): " EP_MSG},
        {{"-N5SENTINEL", NULL}, "-5 (argument 1): " EP_MSG},
        {{"-!", "0xSENTINEL", NULL}, "-! (argument 1): " AP_MSG},
        {{"-@", "1234 SENTINEL", NULL}, "-@ (argument 1): " AP_MSG},
        {{"-9", "32768", NULL}, "-9 (argument 1): " KW_MSG},
        {{"-9", "4294967295", NULL}, "-9 (argument 1): " KW_MSG},
        {{"-A", "12345", NULL}, "-A (argument 1): " HEX16_MSG},
        {{"-A", "FFFFFFFF", NULL}, "-A (argument 1): " HEX16_MSG},
        {{"-2", "-1", NULL}, "-2 (argument 1): " HEX16_MSG},
        {{"-2", "12345", NULL}, "-2 (argument 1): " HEX16_MSG},
        {{"-S", "49:SENTINEL", NULL},
         "-S (argument 1): invalid hex bytes for keystream (format bits:hex[:offset[:step]])"},
        {{"-S", "SENTINEL", NULL}, "-S (argument 1): must be bits:hex[:offset[:step]]"},
        /* a valid key before the bad one loads nothing either */
        {{"-9", "12345", "-9", "SENTINEL", NULL}, "-9 (argument 3): " KW_MSG},
        {{"-A", "1234", "-5", KEY_EP_RUNS, "-S", "49"}, "-S (argument 5): must be bits:hex[:offset[:step]]"},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        run_t* run = run_open();
        if (run == NULL || run_args(run, rows[i].args, 0) != 0) {
            check(0, "an invalid row runs");
            run_close(run);
            continue;
        }
        char what[128];
        DSD_SNPRINTF(what, sizeof what, "invalid row %zu (%s) refused alone", i, rows[i].says);
        check(refused_alone(run, 0, rows[i].says, "SENTINEL"), what);
        DSD_SNPRINTF(what, sizeof what, "invalid row %zu loads no key", i);
        check(no_vendor_key(run->state), what);
        run_close(run);
    }
}

/* Check (1): a key loaded before a refused line stays: the line holds another valid value of the same option and a
   bad one. On main the valid value replaced it, and a bad one disabled or replaced it. */
static void
test_earlier_key_survives(void) {
    static const struct {
        char letter;
        const char* first;
        const char* second;
    } rows[] = {
        {'5', KEY_EP_RUNS, KEY_B_RUNS}, {'!', KEY_EP_RUNS, KEY_B_RUNS}, {'@', KEY_EP_RUNS, KEY_B_RUNS},
        {'9', "21845", "12345"},        {'A', "5A5A", "1234"},          {'2', "BEEF", "1234"},
        {'S', "16:A5A5", "16:0909"},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        run_t* run = run_open();
        if (run == NULL) {
            check(0, "a session");
            continue;
        }
        char opt[3] = {'-', rows[i].letter, '\0'};
        const char* const first[] = {opt, rows[i].first, NULL};
        const char* const then[] = {opt, rows[i].second, opt, "SENTINEL", NULL};
        if (run_args(run, first, 0) != 0 || run->rc != DSD_PARSE_CONTINUE) {
            check(0, "the first key loads");
            run_close(run);
            continue;
        }
        dsd_state* before = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (before == NULL) {
            run_close(run);
            check(0, "a copy");
            continue;
        }
        DSD_MEMCPY(before, run->state, sizeof(dsd_state));
        char frame_before[49];
        load_voice_frame(frame_before);
        if (rows[i].letter == '5') {
            (void)tyt_ep_aes_apply_frame49(run->state, frame_before);
        } else if (rows[i].letter == '!') {
            (void)tyt_ap_pc4_apply_frame49(run->state, frame_before);
        }
        const int ran = run_args(run, then, 0);
        char frame_after[49];
        load_voice_frame(frame_after);
        if (rows[i].letter == '5') {
            (void)tyt_ep_aes_apply_frame49(run->state, frame_after);
        } else if (rows[i].letter == '!') {
            (void)tyt_ap_pc4_apply_frame49(run->state, frame_after);
        }
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "-%c: the line with a valid and a bad value is refused", rows[i].letter);
        check(ran == 0 && run->rc == DSD_PARSE_ERROR && run->exit_rc == 1, what);
        DSD_SNPRINTF(what, sizeof what, "-%c: the earlier key stays, flag, material and all", rows[i].letter);
        check(vendor_state_same(before, run->state) && memcmp(frame_before, frame_after, sizeof frame_before) == 0,
              what);
        free(before);
        run_close(run);
    }
}

/* Issue #991: -9, -A and -S share one keystream. Two on one line load the last one, as it loads alone, and stderr says
   once which key it replaced; a line whose later value is bad loads neither. */
static void
test_last_shared_key_wins(void) {
    static const struct {
        const char* opt;
        const char* value;
        const char* bad;
        const char* name;
    } keys[] = {
        {"-9", "12345", "SENTINEL", "Kenwood scrambler keystream"},
        {"-A", "5A5A", "SENTINEL", "Anytone BP keystream"},
        {"-S", "16:0909:3:7", "49:SENTINEL", "XOR keystream"},
    };

    for (size_t a = 0; a < 3; a++) {
        for (size_t b = 0; b < 3; b++) {
            if (a == b) {
                continue;
            }
            char what[128];
            char notice[192];
            run_t* alone = run_open();
            run_t* both = run_open();
            const char* const one[] = {keys[b].opt, keys[b].value, NULL};
            const char* const two[] = {keys[a].opt, keys[a].value, keys[b].opt, keys[b].value, NULL};
            const char* const bad[] = {keys[a].opt, keys[a].value, keys[b].opt, keys[b].bad, NULL};
            DSD_SNPRINTF(what, sizeof what, "%s then %s loads %s alone", keys[a].opt, keys[b].opt, keys[b].opt);
            const int ran = alone != NULL && both != NULL && run_args(alone, one, 0) == 0 && run_args(both, two, 0) == 0
                            && alone->rc == DSD_PARSE_CONTINUE && both->rc == DSD_PARSE_CONTINUE;
            check(ran && vendor_state_same(alone->state, both->state), what);
            DSD_SNPRINTF(notice, sizeof notice, "DMR %s replaces the %s: only one of -9, -A and -S applies at a time\n",
                         keys[b].name, keys[a].name);
            const char* said = ran ? strstr(both->err, notice) : NULL;
            DSD_SNPRINTF(what, sizeof what, "%s then %s says so once, and never alone", keys[a].opt, keys[b].opt);
            check(said != NULL && strstr(said + strlen(notice), " replaces ") == NULL
                      && strstr(alone->err, " replaces ") == NULL,
                  what);
            run_close(alone);
            run_close(both);

            run_t* refused = run_open();
            DSD_SNPRINTF(what, sizeof what, "%s then a bad %s loads neither", keys[a].opt, keys[b].opt);
            check(refused != NULL && run_args(refused, bad, 0) == 0 && refused->rc == DSD_PARSE_ERROR
                      && refused->exit_rc == 1 && no_vendor_key(refused->state)
                      && strstr(refused->err, " replaces ") == NULL,
                  what);
            run_close(refused);
        }
    }
}

/* Check (2): a checked loader given a value it does not take writes nothing, on a fully keyed state: every bit of
   both keystream arrays (within and beyond each loader's write extent), both counters, every flag; the process-wide
   EP and PC4 keystreams turn a frame as before. */
static void
test_checked_refusal_writes_nothing(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsd_state* copy = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (state == NULL || copy == NULL) {
        free(state);
        free(copy);
        check(0, "states");
        return;
    }
    initState(state);
    dsd_test_quiet_stderr quiet;
    (void)dsd_test_quiet_stderr_begin(&quiet);
    const int keyed = tyt_ep_aes_key_load_checked(state, KEY_EP_RUNS, 0) == DSD_KEY_LOAD_OK
                      && tyt_ap_pc4_key_load_checked(state, KEY_EP_RUNS, 0) == DSD_KEY_LOAD_OK
                      && retevis_rc2_key_load_checked(state, KEY_EP_RUNS, 0) == DSD_KEY_LOAD_OK
                      && ken_dmr_scrambler_key_load_checked(state, "21845", 0) == DSD_KEY_LOAD_OK
                      && straight_mod_xor_key_load_checked(state, "49:123456789ABC80:3:49", 0, NULL) == DSD_KEY_LOAD_OK
                      && anytone_bp_key_load_checked(state, "5A5A", 0) == DSD_KEY_LOAD_OK;
    check(keyed, "every vendor key loads");
    for (size_t i = 0; i < sizeof state->static_ks_bits[0]; i++) {
        state->static_ks_bits[0][i] = (uint8_t)(i & 1U);
        state->static_ks_bits[1][i] = (uint8_t)((i >> 1) & 1U);
    }
    state->static_ks_counter[0] = 77;
    state->static_ks_counter[1] = 99;
    state->tyt_bp = 1;
    state->tyt_bp_key = 0xBEEFU;
    char ep_before[49];
    char ap_before[49];
    load_voice_frame(ep_before);
    load_voice_frame(ap_before);
    (void)tyt_ep_aes_apply_frame49(state, ep_before);
    (void)tyt_ap_pc4_apply_frame49(state, ap_before);
    DSD_MEMCPY(copy, state, sizeof(dsd_state));

    static const struct {
        const char* name;
        checked_loader load;
        const char* bad;
    } rows[] = {
        {"EP", tyt_ep_aes_key_load_checked, "zz"},
        {"EP", tyt_ep_aes_key_load_checked, KEY_EP_RUNS " 1"},
        {"PC4", tyt_ap_pc4_key_load_checked, "0123"},
        {"RC2", retevis_rc2_key_load_checked, "zz"},
        {"Kenwood", ken_dmr_scrambler_key_load_checked, "32768"},
        {"Anytone", anytone_bp_key_load_checked, "12345"},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "%s checked loader refuses its bad value", rows[i].name);
        check(rows[i].load(state, rows[i].bad, 0) == DSD_KEY_LOAD_INVALID, what);
    }
    int reason = 0;
    check(straight_mod_xor_key_load_checked(state, "49:zz", 0, &reason) == DSD_KEY_LOAD_INVALID && reason != 0,
          "static checked loader refuses its bad value, with a reason");
    (void)dsd_test_quiet_stderr_end(&quiet);
    char ep_after[49];
    char ap_after[49];
    load_voice_frame(ep_after);
    load_voice_frame(ap_after);
    (void)tyt_ep_aes_apply_frame49(state, ep_after);
    (void)tyt_ap_pc4_apply_frame49(state, ap_after);
    check(vendor_state_same(copy, state), "no refusal wrote any vendor key field, bit or counter");
    check(memcmp(ep_before, ep_after, sizeof ep_before) == 0 && memcmp(ap_before, ap_after, sizeof ap_before) == 0,
          "the EP and PC4 keystreams are as they were");
    freeState(state);
    free(state);
    free(copy);
}

/* A valid config with one profile, for the bootstrap's one-shots. */
typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char ini[DSD_TEST_PATH_MAX];
} config_fixture;

static int
config_fixture_make(config_fixture* f) {
    if (!dsd_test_mkdtemp(f->dir, sizeof f->dir, "core_vendor_keys_cfg")
        || dsd_test_path_join(f->ini, sizeof f->ini, f->dir, "keys.ini") != 0) {
        return -1;
    }
    FILE* fp = dsd_fopen_private(f->ini, "wb");
    if (fp == NULL) {
        return -1;
    }
    (void)fputs("[mode]\ndecode = \"auto\"\n\n[profile.night]\nmode.decode = \"dmr\"\n", fp);
    return fclose(fp) == 0 ? 0 : -1;
}

/* Check (3): the bootstrap refuses a malformed key before and after each one-shot (-h, --print-config,
   --list-profiles, --validate-config of a valid config) before anything prints: one line on stderr, nothing on
   stdout. On main the loader ran (and printed) and then the one-shot ran. Controls: a valid key with the one-shot
   runs it; the structural refusals still come first. */
static void
test_bootstrap_refuses_before_one_shots(const config_fixture* f) {
    const char* ini = f->ini;

    const struct {
        const char* args[7];
        const char* says;
    } rows[] = {
        {{"--config", ini, "-5", "SENTINEL", "-h", NULL}, "-5 (argument 3): " EP_MSG},
        {{"-h", "-9", "99999", NULL}, "-9 (argument 2): " KW_MSG},
        {{"-A", "SENTINEL", "--config", ini, "--print-config", NULL}, "-A (argument 1): " HEX16_MSG},
        {{"--config", ini, "--print-config", "-2", "-1", NULL}, "-2 (argument 4): " HEX16_MSG},
        {{"-S", "49:SENTINEL", "--config", ini, "--list-profiles", NULL},
         "-S (argument 1): invalid hex bytes for keystream (format bits:hex[:offset[:step]])"},
        {{"--config", ini, "--list-profiles", "-!", "0x", NULL}, "-! (argument 4): " AP_MSG},
        {{"-@", "SENTINEL", "--validate-config", ini, NULL}, "-@ (argument 1): " AP_MSG},
        {{"--validate-config", ini, "-N5SENTINEL", NULL}, "-5 (argument 3): " EP_MSG},
        /* structural controls: a structural refusal still comes first */
        {{"-5", "--print-config", NULL}, "-5 needs a value, but an option follows it"},
        {{"-5", "zz", "-r", NULL}, "-r needs at least one MBE file to play"},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        run_t* run = run_open();
        if (run == NULL || run_args(run, rows[i].args, 1) != 0) {
            check(0, "a bootstrap row runs");
            run_close(run);
            continue;
        }
        char what[128];
        DSD_SNPRINTF(what, sizeof what, "bootstrap row %zu (%s) refused before anything", i, rows[i].says);
        check(refused_alone(run, 1, rows[i].says, "SENTINEL"), what);
        DSD_SNPRINTF(what, sizeof what, "bootstrap row %zu loads no key", i);
        check(no_vendor_key(run->state), what);
        run_close(run);
    }
    /* -5 '' is the empty-value refusal it was */
    run_t* run = run_open();
    const char* const empty[] = {"-5", "", "--print-config", NULL};
    check(run != NULL && run_args(run, empty, 1) == 0 && run->rc == DSD_BOOTSTRAP_ERROR && run->exit_rc == 1
              && run->out[0] == '\0' && strstr(run->err, "-5") != NULL,
          "-5 '' is refused before the config prints");
    run_close(run);

    /* controls: valid keys with each one-shot run it, the key never printed */
    const struct {
        const char* args[7];
        const char* out_has;
        const char* hidden;
    } controls[] = {
        {{"--config", ini, "-5", KEY_EP_ONE, "--print-config", NULL}, "[mode]", "736B9A9C"},
        {{"--config", ini, "-9", "12345", "--list-profiles", NULL}, "night", "12345"},
        {{"-A", "5A5A", "-h", NULL}, "Usage", "5A5A"},
    };

    for (size_t i = 0; i < sizeof controls / sizeof controls[0]; i++) {
        run = run_open();
        const int ran = run != NULL && run_args(run, controls[i].args, 1) == 0;
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "bootstrap control %zu runs its one-shot", i);
        check(ran && run->rc == DSD_BOOTSTRAP_EXIT && run->exit_rc == 0 && strstr(run->out, controls[i].out_has), what);
        DSD_SNPRINTF(what, sizeof what, "bootstrap control %zu prints no key", i);
        check(ran && strstr(run->out, controls[i].hidden) == NULL && strstr(run->err, controls[i].hidden) == NULL,
              what);
        if (ran && run->rc != DSD_BOOTSTRAP_EXIT) {
            DSD_FPRINTF(stderr, "  rc %d exit %d\n  %s\n", run->rc, run->exit_rc, run->err);
        }
        run_close(run);
    }
}

/* -2 has its own key field: it writes no Hytera key word, so the talkgroup key autoload's hold on the working key, both
   its key copies, the flags and the slot records stay, whether -2 takes the value or refuses it; and no other key
   option or key file touches the -2 key. On main -2 kept its key in H: a Hytera key or a key file's unload replaced
   it while tyt_bp stayed on. */
#define TG_AUTOLOAD 123U
#define TG_KEY      0x33ULL
#define OPERATOR_BP 70ULL

static void
autoload_seed(dsd_state* state) {
    state->K = OPERATOR_BP;
    state->basic_key_present = 1U;
    const uint32_t cell = keyring_dmr_tg_key_cell(TG_AUTOLOAD);
    state->rkey_array[cell] = TG_KEY;
    state->rkey_array_loaded[cell] = 1U;
    uint32_t from = 0U;
    check(keyring_dmr_tg_autoload_apply(state, 0U, TG_AUTOLOAD, &from) == 1 && dsd_dmr_tg_autoload_holds(state),
          "the autoload keys the talkgroup's call");
}

static void
test_tyt_bp_and_the_autoload(void) {
    run_t* run = run_open();
    if (run == NULL) {
        check(0, "a session");
        return;
    }
    autoload_seed(run->state);
    dsd_state* before = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (before == NULL) {
        run_close(run);
        check(0, "a copy");
        return;
    }
    DSD_MEMCPY(before, run->state, sizeof(dsd_state));
    const char* const bad[] = {"-2", "-1", NULL};
    check(run_args(run, bad, 0) == 0 && refused_alone(run, 0, "-2 (argument 1): " HEX16_MSG, NULL), "-2 -1 is refused");
    const dsd_state* s = run->state;
    check(s->tyt_bp == 0 && s->tyt_bp_key == 0U && s->H == before->H && s->K == before->K
              && dsd_dmr_tg_autoload_holds(s) && autoload_same(s, before)
              && s->basic_key_present == before->basic_key_present
              && s->hytera_key_segments == before->hytera_key_segments,
          "a refused -2 leaves the autoload's ownership, both key copies, the flags and the slot records");

    const char* const good[] = {"-2", "BEEF", NULL};
    check(run_args(run, good, 0) == 0 && run->rc == DSD_PARSE_CONTINUE, "-2 BEEF loads");
    check(s->tyt_bp == 1 && s->tyt_bp_key == 0xBEEFU && s->H == before->H && s->K == before->K
              && dsd_dmr_tg_autoload_holds(s) && autoload_same(s, before)
              && s->basic_key_present == before->basic_key_present
              && s->hytera_key_segments == before->hytera_key_segments,
          "a valid -2 arms its own key and leaves the autoload's hold and the working key as they were");
    check(strstr(run->err, "BEEF") == NULL && strstr(run->err, "[redacted]") != NULL, "the -2 notice is redacted");
    free(before);
    run_close(run);
}

static void
test_tyt_bp_beside_other_keys(void) {
    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "core_vendor_keys_csv")
        || dsd_test_path_join(csv, sizeof csv, dir, "keys.csv") != 0) {
        check(0, "a key file's folder");
        return;
    }
    FILE* fp = dsd_fopen_private(csv, "wb");
    int written = 0;
    if (fp != NULL) {
        written = fputs("keyid,value\n7,1234\n", fp) >= 0;
        written &= fclose(fp) == 0;
    }
    check(written, "a key file");

    const struct {
        const char* args[5];
        unsigned long long hytera;
        int keyloader;
    } rows[] = {
        {{"-2", "BEEF", "-H", "1234567890", NULL}, 0x1234567890ULL, 0},
        {{"-H", "1234567890", "-2", "BEEF", NULL}, 0x1234567890ULL, 0},
        {{"-2", "BEEF", "-k", csv, NULL}, 0ULL, 1},
        {{"-k", csv, "-2", "BEEF", NULL}, 0ULL, 1},
    };

    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char what[96];
        run_t* run = run_open();
        const int ran = run != NULL && run_args(run, rows[i].args, 0) == 0 && run->rc == DSD_PARSE_CONTINUE;
        DSD_SNPRINTF(what, sizeof what, "%s with %s: the -2 key and the other are both whole", rows[i].args[0],
                     rows[i].args[2]);
        check(ran && run->state->tyt_bp == 1 && run->state->tyt_bp_key == 0xBEEFU && run->state->K1 == rows[i].hytera
                  && run->state->H == rows[i].hytera && run->state->keyloader == rows[i].keyloader,
              what);
        run_close(run);
    }
    static const char* const files[] = {"keys.csv", NULL};
    check(dsd_test_remove_temp_dir(dir, files) == 0, "the key file is removed");
}

/* S8 end to end: a valid Retevis AP key whose schedule cannot be allocated stops the start, through the parser and
   the bootstrap: exit 1, one line, no load notice, no key, no config printed. -h before it is a separate control (the
   one-shot runs first, the key is never reached). A replacement that cannot be allocated keeps the earlier key. */
static void
test_rc2_allocation_failure_stops_the_start(const config_fixture* f) {
    const char* const both[] = {"-@", KEY_EP_RUNS, "--config", f->ini, "--print-config", "--show-keys", NULL};
    for (int boot = 0; boot < 2; boot++) {
        run_t* run = run_open();
        if (run == NULL) {
            check(0, "a session");
            continue;
        }
        dsd_rc2_test_alloc_fail_after(0);
        const int ran = run_args(run, both, boot);
        dsd_rc2_test_alloc_fail_after(-1);
        /* the bootstrap loads the named config (and says so) before the parse; the refusal is the last line */
        static const char k_oom[] = "-@: out of memory while loading the key\n";
        const size_t len = strlen(run->err);
        const int last_line = len >= sizeof k_oom - 1U && strcmp(run->err + len - (sizeof k_oom - 1U), k_oom) == 0
                              && (boot || strcmp(run->err, k_oom) == 0);
        const int rc_ok = run->rc == k_refused_rc[boot != 0];
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "%s: an RC2 allocation failure stops the start", boot ? "bootstrap" : "parser");
        check(ran == 0 && rc_ok && run->exit_rc == 1 && last_line && run->out[0] == '\0', what);
        check(run->state->retevis_ap == 0 && run->state->rc2_context == NULL && strstr(run->err, "key loaded") == NULL
                  && strstr(run->err, "736B9A9C") == NULL,
              "no RC2 key, no load notice, no key text");
        if (!(rc_ok && last_line)) {
            DSD_FPRINTF(stderr, "  rc %d exit %d\n  %s\n  %.200s\n", run->rc, run->exit_rc, run->err, run->out);
        }
        run_close(run);
    }

    run_t* run = run_open();
    const char* const help_first[] = {"-h", "-@", KEY_EP_RUNS, NULL};
    if (run != NULL) {
        dsd_rc2_test_alloc_fail_after(0);
        const int ran = run_args(run, help_first, 1);
        dsd_rc2_test_alloc_fail_after(-1);
        check(ran == 0 && run->rc == DSD_BOOTSTRAP_EXIT && run->exit_rc == 0 && strstr(run->out, "Usage") != NULL
                  && run->state->retevis_ap == 0,
              "-h before -@ prints the usage and never reaches the key");
    }
    run_close(run);

    run = run_open();
    const char* const first[] = {"-@", KEY_EP_RUNS, NULL};
    const char* const second[] = {"-@", KEY_B_RUNS, NULL};
    if (run == NULL || run_args(run, first, 0) != 0 || run->state->rc2_context == NULL) {
        check(0, "the first RC2 key loads");
        run_close(run);
        return;
    }
    const void* const context = run->state->rc2_context;
    dsd_rc2_test_alloc_fail_after(0);
    const int ran = run_args(run, second, 0);
    dsd_rc2_test_alloc_fail_after(-1);
    check(ran == 0 && refused_alone(run, 0, "-@: out of memory while loading the key", NULL)
              && run->state->rc2_context == context && run->state->retevis_ap == 1,
          "a replacement that cannot be allocated keeps the earlier RC2 key");
    run_close(run);
}

int
main(void) {
    static const char* const exported[] = {"DSD_NEO_CONFIG", "DSD_NEO_DMR_T3_CALC_CSV", "DSD_NEO_API_PORT",
                                           "DSD_NEO_API_TOKEN", "DSD_NEO_API_TOKEN_FILE"};
    for (size_t i = 0; i < sizeof exported / sizeof exported[0]; i++) {
        (void)dsd_test_unsetenv(exported[i]);
    }
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    dsd_neo_config_init();
    config_fixture f;
    if (config_fixture_make(&f) != 0) {
        DSD_FPRINTF(stderr, "FAIL: config fixture\n");
        return 1;
    }
    test_valid_values_load();
    test_invalid_values_refused();
    test_earlier_key_survives();
    test_last_shared_key_wins();
    test_checked_refusal_writes_nothing();
    test_bootstrap_refuses_before_one_shots(&f);
    test_tyt_bp_and_the_autoload();
    test_tyt_bp_beside_other_keys();
    test_rc2_allocation_failure_stops_the_start(&f);
    static const char* const files[] = {"keys.ini", NULL};
    check(dsd_test_remove_temp_dir(f.dir, files) == 0, "the config fixture is removed");
    if (g_failures == 0) {
        printf("CORE_VENDOR_KEYS: OK\n");
    }
    return g_failures == 0 ? 0 : 1;
}
