// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* dsd_runtime_read_start(): what a typed start will come to, and that looking leaves no trace. */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/log.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "test_env.h"
#include "test_support.h"

#define ARGS_MAX 6

static const char k_config[] = "DSD_NEO_CONFIG";
static const char k_calc[] = "DSD_NEO_DMR_T3_CALC_CSV";

static int g_logged;

static void
count_line(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)text;
    (void)ctx;
    g_logged++;
}

static void
set_variable(const char* name, const char* value) {
    assert((value != NULL ? dsd_test_setenv(name, value, 1) : dsd_test_unsetenv(name)) == 0);
}

static int
count_name(const char* name, void* count) {
    (void)name;
    ++*(int*)count;
    return 0;
}

static int
files_here(void) {
    int count = 0;
    assert(dsd_dir_list_all(".", count_name, &count) == 0);
    return count;
}

/* Looks at the line @p args, and that nothing is another one after it: the line, what was logged and printed, the files,
   and what this session and the next one read from the environment. */
static dsd_start_outlook
look(const char* const* args, int want_refused) {
    static const char k_mine[] = "DSD_NEO_TEST_OF_THIS_SESSION";
    char storage[ARGS_MAX + 1][64];
    char* argv[ARGS_MAX + 2];
    int argc = 1;
    DSD_SNPRINTF(storage[0], sizeof storage[0], "%s", "dsd-neo");
    for (; args[argc - 1] != NULL; argc++) {
        assert(argc <= ARGS_MAX);
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[argc - 1]);
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = storage[i];
    }
    argv[argc] = NULL;
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, k_mine, "kept") == 0);
    const int files = files_here();
    g_logged = 0;
    dsd_test_capture_stderr capture;
    assert(dsd_test_capture_stderr_begin(&capture, "read_start") == 0);
    dsd_start_outlook out;
    DSD_MEMSET(&out, 0x5A, sizeof out);
    const int refused = dsd_runtime_read_start(argc, argv, &out);
    char said[256];
    assert(dsd_test_capture_stderr_end(&capture) == 0);
    assert(dsd_test_capture_stderr_read(&capture, said, sizeof said) == 0 && said[0] == '\0');
    assert(g_logged == 0 && files_here() == files);
    for (int i = 1; i < argc; i++) {
        assert(argv[i] == storage[i] && strcmp(argv[i], args[i - 1]) == 0);
    }
    char kept[8];
    assert(dsd_env_copy(k_mine, kept, sizeof kept) == sizeof "kept" && strcmp(kept, "kept") == 0);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    if (refused != want_refused) {
        DSD_FPRINTF(stderr, "%s: refused %d\n", args[0] != NULL ? args[0] : "no option", refused);
        assert(0);
    }
    return out;
}

static void
expect(const char* const* args, int ends, int asks_setup) {
    const dsd_start_outlook out = look(args, 0);
    if (!out.ends_by_itself != !ends || !out.asks_setup != !asks_setup) {
        DSD_FPRINTF(stderr, "%s: ends %d, setup %d\n", args[0] != NULL ? args[0] : "no option", out.ends_by_itself,
                    out.asks_setup);
        assert(0);
    }
}

#define LINE(...) ((const char* const[]){__VA_ARGS__, NULL})

static void
test_ends_by_itself(void) {
    static const char* const k_alone[] = {"-h",
                                          "-O",
                                          "-Nh",
                                          "--rtl-list",
                                          "--airspy-list",
                                          "--print-config",
                                          "--dump-config-template",
                                          "--validate-config",
                                          "--list-profiles",
                                          "--iq-info=a.iq.json"};
    for (size_t i = 0; i < sizeof k_alone / sizeof k_alone[0]; i++) {
        expect(LINE(k_alone[i]), 1, 0);
        expect(LINE("-N", k_alone[i]), 1, 0);
        expect(LINE(k_alone[i], "-i", "rtl"), 1, 0);
    }
    expect(LINE("--iq-info", "a.iq.json"), 1, 0);
    expect(LINE("--calc-lcn", "a.csv"), 1, 0);
    expect(LINE("--validate-config", "a.ini"), 1, 0);
    expect(LINE("-i", "rtl", "-h"), 1, 0);
    set_variable(k_calc, "a.csv");
    expect(LINE("-N"), 1, 0);
    set_variable(k_calc, "");
    expect(LINE("-N"), 0, 0);
    set_variable(k_calc, NULL);
    /* What another option has for its value is none of them, nor is a file after the options. */
    expect(LINE("-M", "-Nh"), 0, 0);
    expect(LINE("-ih.wav"), 0, 0);
    expect(LINE("--api-token", "--print-config"), 0, 0);
    expect(LINE("-r", "a.amb", "--", "b.amb"), 0, 0);
}

static void
test_asks_setup(void) {
    const char* const none[] = {NULL};
    expect(none, 0, 0);
    expect(LINE("-N"), 0, 0);
    expect(LINE("--interactive-setup"), 0, 1);
    expect(LINE("-i", "rtl", "--interactive-setup"), 0, 1);
    expect(LINE("--api-token", "--interactive-setup"), 0, 0);
    /* A config that is named is not looked at. */
    expect(LINE("missing.ini"), 0, 0);
    expect(LINE("--config", "missing.ini", "--interactive-setup"), 0, 1);
}

static void
test_refused(void) {
    static const dsd_start_outlook k_nothing = {0};
    const char* const* const lines[] = {
        LINE("-N", "--no-such-option"),  LINE("-N", "stray"),      LINE("-N", "-M"),
        LINE("-N", "--profile", "desk"), LINE("-N", "-s", "fast"), LINE("-h", "--systems")};
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++) {
        const dsd_start_outlook out = look(lines[i], 1);
        assert(memcmp(&out, &k_nothing, sizeof out) == 0);
    }
}

int
main(void) {
    dsd_test_temp_cwd cwd;
    assert(dsd_test_temp_cwd_enter(&cwd, "read_start") == 0);
    set_variable(k_config, NULL);
    set_variable(k_calc, NULL);
    dsd_neo_log_set_tap(count_line, NULL);
    test_ends_by_itself();
    test_asks_setup();
    test_refused();
    dsd_neo_log_set_tap(NULL, NULL);
    assert(dsd_test_temp_cwd_leave(&cwd) == 0);
    return 0;
}
