// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* getopt() through dsd_getopt_reset(): options clustered in argv[1] are each read once, and a reset starts a new parse
   whether the last one finished or stopped inside a cluster. The MSVC implementation read optind = 1, where a parse
   stands while it reads argv[1]'s cluster, as a reset, so "-Ni ifaudio" returned -N forever. Each parse is bounded
   here, so that fails instead of hanging. */

#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <stdio.h>
#include <string.h>
#if !DSD_COMPILER_MSVC
#include <unistd.h>
#endif

#include "dsd-neo/core/safe_api.h"

enum { k_max_calls = 16 };

/* The options getopt() returns for @p argv (NULL-terminated), after a reset, written as text into @p got ("a b=x" for
   -a, then -b with value x), at most @p limit of them; -1 when the parse does not end by then. */
static int
parse_options(char** argv, const char* optstring, int limit, char* got, size_t got_size) {
    int argc = 0;
    while (argv[argc] != NULL) {
        argc++;
    }
    dsd_getopt_reset();
    got[0] = '\0';
    size_t used = 0U;
    for (int calls = 0; calls < k_max_calls; calls++) {
        if (calls == limit) {
            return 0;
        }
        const int c = getopt(argc, argv, optstring);
        if (c == -1) {
            return 0;
        }
        /* optarg says nothing after an option without a value (musl leaves the last one there): optstring does. */
        const char* spec = c != ':' && c != '?' ? strchr(optstring, c) : NULL;
        const char* value = spec != NULL && spec[1] == ':' && optarg != NULL ? optarg : NULL;
        const int n = DSD_SNPRINTF(got + used, got_size - used, "%s%c%s%s", used > 0U ? " " : "", (char)c,
                                   value != NULL ? "=" : "", value != NULL ? value : "");
        if (n < 0 || (size_t)n >= got_size - used) {
            return -1;
        }
        used += (size_t)n;
    }
    return -1;
}

static int
expect_parse(const char* label, char** argv, const char* optstring, int limit, const char* want) {
    char got[256];
    if (parse_options(argv, optstring, limit, got, sizeof got) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: the parse did not end within %d getopt() calls (got \"%s\")\n", label,
                    k_max_calls, got);
        return 1;
    }
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: got \"%s\", want \"%s\"\n", label, got, want);
        return 1;
    }
    return 0;
}

int
main(void) {
    int rc = 0;
    char prog[] = "dsd-neo";
    char cluster_value[] = "-Ni";
    char value[] = "ifaudio";
    char* argv_cluster_value[] = {prog, cluster_value, value, NULL};
    rc |= expect_parse("-Ni ifaudio", argv_cluster_value, ":Ni:", -1, "N i=ifaudio");

    char cluster[] = "-abc";
    char* argv_cluster[] = {prog, cluster, NULL};
    rc |= expect_parse("-abc", argv_cluster, ":abc", -1, "a b c");

    char attached[] = "-aifile";
    char* argv_attached[] = {prog, attached, NULL};
    rc |= expect_parse("-aifile", argv_attached, ":ai:", -1, "a i=file");

    /* A parse that stops inside argv[1]'s cluster, then a reset: the next parse reads its own argv[1] from the start. */
    char* argv_stopped[] = {prog, cluster, NULL};
    rc |= expect_parse("-abc stopped after -a", argv_stopped, ":abc", 1, "a");
    char c_only[] = "-c";
    char* argv_after_stop[] = {prog, c_only, NULL};
    rc |= expect_parse("-c after a stopped parse", argv_after_stop, ":abc", -1, "c");

    char a_only[] = "-a";
    char b_only[] = "-b";
    char* argv_two[] = {prog, a_only, b_only, NULL};
    rc |= expect_parse("-a -b", argv_two, ":ab", -1, "a b");
    rc |= expect_parse("-a -b again", argv_two, ":ab", -1, "a b");

    if (rc == 0) {
        printf("PLATFORM_GETOPT: OK\n");
    }
    return rc;
}
