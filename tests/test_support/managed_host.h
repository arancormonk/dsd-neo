// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_HOST_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_HOST_H_

/*
 * A program that shares its managed files and runs sessions on them, for the tests of a whole session beside another
 * program: the real start on no input and no output, commands as a remote client sends them, and the parts a second
 * process plays that every such test needs. No program calls dsd_managed_share() yet, so the test is the host that does.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/control_pump.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "file_system_probe.h"
#include "managed_folder.h"
#include "second_process.h"
#include "test_support.h"

#ifdef DSD_TEST_HAS_API
#include <dsd-neo/core/json.h>
#include "api_internal.h"
#endif

#define SECOND "--second"

static dsd_opts* g_opts;
static dsd_state* g_state;

typedef struct {
    const char* name;
    int (*run)(void);
} named_case;

/* The test's cases, and the parts of its second process besides the ones here; each ends with a zero entry. */
static const named_case* test_cases(void);
static const named_case* test_parts(void);
static const char* g_word = ""; /* the second process's last argument */

static int run(int argc, char** argv);

static inline dsd_test_process*
start_second(const char* part, const char* word) {
    const char* const args[] = {SECOND, part, g_marks, word, NULL};
    dsd_test_process* second = dsd_test_process_start(run, args);
    assert(second != NULL);
    return second;
}

static inline void
let_go(dsd_test_process* second) {
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    assert(dsd_test_process_wait(second) == 0);
    dsd_test_mark_clear(g_marks, "let-go");
}

/* Hold the lock between the programs in another process until let_go(). */
static inline dsd_test_process*
start_holder(void) {
    dsd_test_mark_clear(g_marks, "held");
    dsd_test_process* second = start_second("hold-lock", "");
    assert(dsd_test_mark_await(g_marks, "held") == 0);
    return second;
}

/* Another program whose session uses the file @p name from user_goes_on() on, until let_go(). Started before this one
   calls dsd_managed_share(): fork() would hand that on. */
static inline dsd_test_process*
start_user(const char* name) {
    return start_second("use", name);
}

static inline void
user_goes_on(void) {
    assert(dsd_test_mark_set(g_marks, "use") == 0);
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
}

static inline int
second_holds_lock(void) {
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(in_dir("library.lock"), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
    assert(dsd_test_mark_set(g_marks, "held") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    dsd_file_lock_release(lock);
    return 0;
}

static inline int
second_uses(void) {
    assert(dsd_test_mark_await(g_marks, "use") == 0);
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(in_dir(g_word)) == 1);
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_test_mark_set(g_marks, "uses") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    dsd_managed_session_end();
    return 0;
}

static inline void
session_open(void) {
    g_opts = (dsd_opts*)calloc(1, sizeof *g_opts);
    g_state = (dsd_state*)calloc(1, sizeof *g_state);
    assert(g_opts != NULL && g_state != NULL);
    initOpts(g_opts);
    initState(g_state);
}

static inline void
session_close(void) {
    freeState(g_state);
    free(g_state);
    free(g_opts);
}

/* The start of a program with these options, on @p input and no output. */
static inline int
start_on(const char* input, const char* const* options) {
    static char words[32][DSD_TEST_PATH_MAX];
    char* argv[34];
    int argc = 0;
    const char* const always[] = {"dsd-neo", "-i", input, "-o", "null"};
    for (size_t i = 0; i < sizeof always / sizeof always[0]; i++) {
        DSD_SNPRINTF(words[argc++], sizeof words[0], "%s", always[i]);
    }
    for (; *options != NULL; options++) {
        assert(argc < 32);
        DSD_SNPRINTF(words[argc++], sizeof words[0], "%s", *options);
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = words[i];
    }
    argv[argc] = NULL;
    int exit_rc = 0;
    return dsd_runtime_bootstrap(argc, argv, g_opts, g_state, NULL, &exit_rc);
}

/* The same with an input that never delivers and needs nothing opened. */
static inline int
start_with(const char* const* options) {
    const int rc = start_on("m17udp", options);
    g_opts->audio_in_type = AUDIO_IN_NULL;
    g_opts->audio_out_type = 9;
    return rc;
}

#ifdef DSD_TEST_HAS_API
/* What a remote client sends: @p params is the JSON object. */
static inline void
api_send(const char* name, const char* params) {
    char request[3 * DSD_TEST_PATH_MAX];
    dsd_json_node* parsed = NULL;
    dsd_json_buf out;
    char error[96] = "";
    dsd_json_buf_init(&out);
    DSD_SNPRINTF(request, sizeof request, "{\"id\":1,\"cmd\":\"%s\",\"params\":%s}", name, params);
    assert(dsd_json_parse(request, &parsed, error, sizeof error) == 0);
    assert(dsd_api_command_execute(parsed, &out) == 0);
    dsd_json_buf_free(&out);
    dsd_json_free(parsed);
}
#endif

/* Send a command that names a file, as a remote client does or, in a build without the API, a frontend. */
static inline void
send_path(const char* name, int id, const char* path) {
#ifdef DSD_TEST_HAS_API
    char params[2 * DSD_TEST_PATH_MAX + 16];
    size_t n = (size_t)DSD_SNPRINTF(params, sizeof params, "{\"value\":\"");
    for (const char* p = path; *p != '\0'; p++) {
        if (*p == '\\') {
            params[n++] = '\\';
        }
        params[n++] = *p;
    }
    DSD_SNPRINTF(params + n, sizeof params - n, "\"}");
    (void)id;
    api_send(name, params);
#else
    (void)name;
    assert(dsd_app_command_set_string(id, path) > 0);
#endif
}

/* main(), and what a second process comes to. */
static int
run(int argc, char** argv) {
    if (argc == 5 && strcmp(argv[1], SECOND) == 0) {
        managed_folder_in(argv[3]);
        g_word = argv[4];
        static const named_case k_shared_parts[] = {{"hold-lock", second_holds_lock}, {"use", second_uses}};
        for (size_t i = 0; i < 2U; i++) {
            if (strcmp(argv[2], k_shared_parts[i].name) == 0) {
                return k_shared_parts[i].run();
            }
        }
        for (const named_case* part = test_parts(); part->name != NULL; part++) {
            if (strcmp(argv[2], part->name) == 0) {
                return part->run();
            }
        }
        return 2;
    }
    for (const named_case* test = test_cases(); argc == 2 && test->name != NULL; test++) {
        if (strcmp(argv[1], test->name) == 0) {
            managed_folder_make("dsd_neo_managed_host");
            const int rc =
                dsd_test_fs_has_locks(g_marks) ? test->run() : dsd_test_not_checked("locks: this file system has none");
            managed_folder_wipe();
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

int
main(int argc, char** argv) {
    return run(argc, argv);
}

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_HOST_H_ */
