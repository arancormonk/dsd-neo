// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What must hold for every text dsd_json_scan() accepts, for its unit test and its fuzz target. A breach aborts, in
 * every build type. Both functions go as deep as the text nests, so scan with a depth limit. */

#ifndef DSD_NEO_TESTS_JSON_SCAN_CHECK_H
#define DSD_NEO_TESTS_JSON_SCAN_CHECK_H

#include <dsd-neo/core/json.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static inline void
dsd_test_json_require(int holds) {
    if (!holds) {
        abort();
    }
}

/** Each name and value lies inside its container and after what comes before it, and the node counts add up. */
static inline void
dsd_test_json_check_spans(const char* text, size_t len, const dsd_json_span_node* node) {
    dsd_test_json_require(node->start < node->end && node->end <= len);
    size_t from = node->start + 1U;
    size_t seen = 1U;
    for (const dsd_json_span_node* child = dsd_json_span_first(node); child != NULL;
         child = dsd_json_span_next(node, child)) {
        dsd_test_json_require(node->type == DSD_JSON_ARRAY || node->type == DSD_JSON_OBJECT);
        if (node->type == DSD_JSON_OBJECT) {
            dsd_test_json_require(child->name_start >= from && child->name_end >= child->name_start + 2U);
            dsd_test_json_require(text[child->name_start] == '"' && text[child->name_end - 1U] == '"');
            from = child->name_end + 1U; /* the colon */
        } else {
            dsd_test_json_require(child->name_start == 0U && child->name_end == 0U);
        }
        dsd_test_json_require(child->start >= from && child->end < node->end);
        from = child->end + 1U; /* the comma or the closing bracket */
        seen += child->nodes;
        dsd_test_json_check_spans(text, len, child);
    }
    dsd_test_json_require(seen == node->nodes);
}

/* The span of @p node is what the strict parser read as the scalar @p parsed. */
static inline void
dsd_test_json_check_scalar(const char* text, const dsd_json_node* parsed, const dsd_json_span_node* node) {
    const char* literal = NULL;
    int on = 0;
    if (parsed->type == DSD_JSON_STRING) {
        /* A member's name is a string too, so the helper that compares names decodes this one. */
        dsd_json_span_node name = *node;
        name.name_start = node->start;
        name.name_end = node->end;
        dsd_test_json_require(text[node->start] == '"' && text[node->end - 1U] == '"');
        /* The parser reads half a surrogate pair as U+FFFD; the scan's helper keeps the two apart. */
        dsd_test_json_require(strstr(parsed->string, "\xEF\xBF\xBD") != NULL
                              || dsd_json_span_name_is(text, &name, parsed->string, strlen(parsed->string)));
        return;
    }
    if (parsed->type == DSD_JSON_NUMBER) {
        literal = parsed->string;
    } else if (parsed->type == DSD_JSON_NULL) {
        literal = "null";
    } else if (parsed->type == DSD_JSON_BOOL) {
        dsd_test_json_require(dsd_json_as_bool(parsed, &on) == 0);
        literal = on ? "true" : "false";
    } else {
        return;
    }
    const size_t n = strlen(literal);
    dsd_test_json_require(node->end - node->start == n && memcmp(text + node->start, literal, n) == 0);
}

/** The strict parser's tree of the same text has the same values in the same places. */
static inline void
dsd_test_json_check_same(const char* text, const dsd_json_node* parsed, const dsd_json_span_node* node) {
    dsd_test_json_require(parsed->type == node->type);
    dsd_test_json_check_scalar(text, parsed, node);
    const dsd_json_span_node* child = dsd_json_span_first(node);
    for (size_t i = 0U; i < parsed->count; i++) {
        dsd_test_json_require(child != NULL);
        /* The parser reads half a surrogate pair as U+FFFD; the scan's helper keeps the two apart. */
        if (parsed->keys != NULL && strstr(parsed->keys[i], "\xEF\xBF\xBD") == NULL) {
            dsd_test_json_require(dsd_json_span_name_is(text, child, parsed->keys[i], strlen(parsed->keys[i])));
        }
        dsd_test_json_check_same(text, parsed->items[i], child);
        child = dsd_json_span_next(node, child);
    }
    dsd_test_json_require(child == NULL);
}

#endif /* DSD_NEO_TESTS_JSON_SCAN_CHECK_H */
