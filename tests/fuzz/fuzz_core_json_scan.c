// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* dsd_json_scan() on any bytes: what it accepts has spans that lie in the text and nest, and what dsd_json_parse()
 * accepts it accepts too, with the same values in the same places. */

#include <dsd-neo/core/json.h>
#include <dsd-neo/core/safe_api.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz_support.h"
#include "json_scan_check.h"

/* Room for everything the parser takes, and less than the longest input can ask for. */
static const dsd_json_limits k_limits = {DSD_NEO_FUZZ_MAX_INPUT, 20000U, DSD_JSON_MAX_DEPTH + 8};

/* Look the first few members up by their own spelling: the last of that name is this one or a later one. */
static void
check_lookup(const char* text, const dsd_json_span_node* root) {
    int looked_up = 0;
    for (const dsd_json_span_node* m = dsd_json_span_first(root); m != NULL && looked_up < 8;
         m = dsd_json_span_next(root, m), looked_up++) {
        const char* name = text + m->name_start + 1U;
        const size_t len = (m->name_end > 0U) ? m->name_end - m->name_start - 2U : 0U;
        const int plain = m->name_end > 0U && memchr(name, '\\', len) == NULL;
        const dsd_json_span_node* last = plain ? dsd_json_span_member(text, root, name, len) : NULL;
        dsd_test_json_require(!plain || last >= m);
    }
}

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == NULL) {
        return 0;
    }
    size = dsd_fuzz_bounded_size(size);

    /* The scan gets the bytes as they are: the fuzzer's buffer ends where they do. */
    const char* text = (const char*)data;
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err;
    if (dsd_json_scan(text, size, &k_limits, &root, &err) == 0) {
        dsd_test_json_require(root != NULL && err.code == DSD_JSON_SCAN_OK);
        dsd_test_json_check_spans(text, size, root);
        check_lookup(text, root);
    } else {
        dsd_test_json_require(root == NULL && err.code != DSD_JSON_SCAN_OK && err.at <= size && err.what != NULL);
    }
    dsd_json_scan_free(root);

    /* The parser reads up to the first NUL. */
    char* line = (char*)malloc(size + 1U);
    if (line == NULL) {
        return 0;
    }
    DSD_MEMCPY(line, data, size);
    line[size] = '\0';
    dsd_json_node* parsed = NULL;
    if (dsd_json_parse(line, &parsed, NULL, 0U) == 0) {
        dsd_json_span_node* same = NULL;
        dsd_test_json_require(dsd_json_scan(line, strlen(line), &k_limits, &same, NULL) == 0);
        dsd_test_json_check_same(line, parsed, same);
        dsd_json_scan_free(same);
    }
    dsd_json_free(parsed);
    free(line);
    return 0;
}
