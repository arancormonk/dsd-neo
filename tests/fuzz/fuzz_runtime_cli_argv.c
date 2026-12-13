// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The command-line checks run before anything else (issue #1037): the structural check, then the value pass, and the
 * refusal's message. The input is a list of NUL-separated arguments. Neither check may read past the argv, and no
 * message may carry an argument's text or anything but printable ASCII.
 */

#include <dsd-neo/runtime/cli.h>

#include <stdlib.h>
#include <string.h>

#include "fuzz_support.h"

#define FUZZ_ARGV_MAX 24

/* The message holds printable ASCII only, and none of the arguments a value could be: one of 32 bytes or more with no
   space or '-' first (no fixed wording holds one), and none holding "SENTINEL" (the seeds put it in swallowed options
   such as `--api-token=SENTINEL...` and `-HSENTINEL...`, and no option name holds it). */
static void
fuzz_check_message(const char* msg, char** argv, int argc) {
    for (const unsigned char* p = (const unsigned char*)msg; *p != '\0'; p++) {
        if (*p < 0x20U || *p > 0x7EU) {
            abort();
        }
    }
    if (strstr(msg, "SENTINEL") != NULL) {
        abort();
    }
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (strlen(a) >= 32U && a[0] != '-' && strchr(a, ' ') == NULL && strstr(msg, a) != NULL) {
            abort();
        }
    }
}

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == NULL) {
        return 0;
    }
    static char buf[4096];
    size = size >= sizeof buf ? sizeof buf - 1U : size;
    if (size > 0U) {
        DSD_MEMCPY(buf, data, size);
    }
    buf[size] = '\0';

    char prog[] = "dsd-neo";
    char* argv[FUZZ_ARGV_MAX + 2];
    int argc = 0;
    argv[argc++] = prog;
    size_t start = 0U;
    while (start <= size && argc < FUZZ_ARGV_MAX + 1) {
        argv[argc++] = buf + start;
        start += strlen(buf + start) + 1U;
    }
    argv[argc] = NULL;

    dsd_cli_argv_check chk;
    dsd_cli_argv_status st = dsd_cli_check_argv(argc, argv, &chk);
    if (st == DSD_CLI_ARGV_OK) {
        st = dsd_cli_check_values(argc, argv, &chk);
    }
    if (st != chk.status || (st != DSD_CLI_ARGV_OK && (chk.index < 0 || chk.index >= argc))) {
        abort();
    }
    char msg[256];
    (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
    if ((st == DSD_CLI_ARGV_OK) != (msg[0] == '\0')) {
        abort();
    }
    fuzz_check_message(msg, argv, argc);
    return 0;
}
