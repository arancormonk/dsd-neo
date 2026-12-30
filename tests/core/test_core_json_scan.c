// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The two readers of <dsd-neo/core/json.h> side by side: dsd_json_parse(), which the control API gives untrusted
 * requests to, and dsd_json_scan(), which only finds where the values of a text lie. Each case states the answer of
 * both, so a change to the grammar code they share cannot move one of them unseen. Built with json.c itself and its
 * test hooks, so that allocations can be made to fail. */

#include <assert.h>
#include <dsd-neo/core/json.h>
#include <dsd-neo/core/safe_api.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_scan_check.h"
#include "locale_test_support.h"

/* What the scan is allowed in the cases that are not about a limit. */
static const dsd_json_limits k_wide = {(size_t)1 << 24, 1000000U, DSD_JSON_MAX_DEPTH};

/*============================================================================
 * One text through both readers
 *============================================================================*/

typedef struct {
    const char* label;
    const char* text;
    size_t len;
    const char* strict_err; /* the strict parser's message; NULL when it accepts the text */
    dsd_json_scan_code scan;
    size_t scan_at; /* where the scan stopped; unused when it accepts the text */
} json_case;

/* sizeof keeps a NUL inside the literal, which strlen() would stop at. */
#define TEXT(literal) (literal), (sizeof(literal) - 1U)
#define OK            DSD_JSON_SCAN_OK, 0U
#define BAD_AT(at)    DSD_JSON_SCAN_GRAMMAR, (at)

static void
fail_case(const char* label, const char* reader, const char* got) {
    DSD_FPRINTF(stderr, "%s: %s gives %s\n", label, reader, got);
    abort();
}

static void
check_strict(const char* label, const char* text, const char* want_err) {
    dsd_json_node* root = NULL;
    char err[96] = "";
    const int rc = dsd_json_parse(text, &root, err, sizeof err);
    const int as_wanted = (want_err == NULL) ? (rc == 0 && root != NULL && err[0] == '\0')
                                             : (rc == -1 && root == NULL && strcmp(err, want_err) == 0);
    dsd_json_free(root);
    if (!as_wanted) {
        fail_case(label, "the parser", (rc == 0) ? "a tree" : err);
    }
}

/* The scan reads a copy that ends at the last byte, so that a sanitizer sees a read past the length. */
static void
check_scan(const char* label, const char* text, size_t len, dsd_json_scan_code want, size_t want_at) {
    char* exact = (char*)malloc(len + (len == 0U));
    assert(exact != NULL);
    DSD_MEMCPY(exact, text, len);
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err = {DSD_JSON_SCAN_ARGUMENT, 77U, NULL};
    const int rc = dsd_json_scan(exact, len, &k_wide, &root, &err);
    assert((rc == 0) == (err.code == DSD_JSON_SCAN_OK) && (rc == 0) == (root != NULL) && err.what != NULL);
    if (err.code != want || (rc != 0 && err.at != want_at)) {
        char got[160];
        DSD_SNPRINTF(got, sizeof got, "code %d at %lu (%s)", (int)err.code, (unsigned long)err.at, err.what);
        fail_case(label, "the scan", got);
    }
    if (root != NULL) {
        dsd_test_json_check_spans(exact, len, root);
    }
    dsd_json_scan_free(root);
    free(exact);
}

static void
run_cases(const json_case* cases, size_t count) {
    for (size_t i = 0U; i < count; i++) {
        check_strict(cases[i].label, cases[i].text, cases[i].strict_err);
        check_scan(cases[i].label, cases[i].text, cases[i].len, cases[i].scan, cases[i].scan_at);
    }
}

#define RUN(cases) run_cases((cases), sizeof(cases) / sizeof((cases)[0]))

/* Where the two readers part. */
static void
test_differences(void) {
    static const json_case k_cases[] = {
        {"byte order mark", TEXT("\xEF\xBB\xBF{}"), "unexpected character", OK},
        {"byte order mark, then white space", TEXT("\xEF\xBB\xBF \n1"), "unexpected character", OK},
        {"byte order mark alone", TEXT("\xEF\xBB\xBF"), "unexpected character", BAD_AT(3U)},
        {"two byte order marks", TEXT("\xEF\xBB\xBF\xEF\xBB\xBF{}"), "unexpected character", BAD_AT(3U)},
        {"half a byte order mark", TEXT("\xEF\xBB{}"), "unexpected character", BAD_AT(0U)},
        {"byte order mark after white space", TEXT(" \xEF\xBB\xBF{}"), "unexpected character", BAD_AT(1U)},
        {"byte order mark in a text", TEXT("\"\xEF\xBB\xBF\""), NULL, OK},
        {"escaped NUL in a text", TEXT("\"a\\u0000b\""), "NUL in string", OK},
        {"escaped NUL in a name", TEXT("{\"a\\u0000b\":1}"), "NUL in string", OK},
        {"NUL byte after the value", TEXT("1\0"), NULL, BAD_AT(1U)},
        {"NUL byte in a text", TEXT("\"a\0b\""), "unterminated string", BAD_AT(2U)},
        {"NUL byte before the value", TEXT("\0{}"), "unexpected end of input", BAD_AT(0U)},
        {"past the largest double", TEXT("1e999"), "number out of range", OK},
        {"past the smallest double", TEXT("[-1e999]"), "number out of range", OK},
        {"65 digits", TEXT("12345678901234567890123456789012345678901234567890123456789012345"), "number too long", OK},
    };
    RUN(k_cases);
}

/* What both accept. The parser's reading of these is in test_strict_values(). */
static void
test_accepted_by_both(void) {
    static const json_case k_cases[] = {
        {"null", TEXT("null"), NULL, OK},
        {"true", TEXT(" true "), NULL, OK},
        {"false", TEXT("\t\r\nfalse\n"), NULL, OK},
        {"empty text", TEXT("\"\""), NULL, OK},
        {"empty containers", TEXT("[ [ ] , { } , {\"\":[]} ]"), NULL, OK},
        {"every short escape", TEXT("\"\\\"\\\\\\/\\b\\f\\n\\r\\t\""), NULL, OK},
        {"surrogate pair", TEXT("\"\\ud83d\\ude00\""), NULL, OK},
        {"high surrogate alone", TEXT("\"\\ud800x\""), NULL, OK},
        {"low surrogate alone", TEXT("\"\\udc00\""), NULL, OK},
        {"surrogates the wrong way round", TEXT("\"\\ude00\\ud83d\""), NULL, OK},
        {"high surrogate, then an escape of another kind", TEXT("\"\\ud800\\n\""), NULL, OK},
        {"half a pair in a name", TEXT("{\"\\ud800\":1}"), NULL, OK},
        {"equal names", TEXT("{\"a\":1,\"a\":2}"), NULL, OK},
        {"names equal once decoded", TEXT("{\"uid\":1,\"\\u0075id\":2}"), NULL, OK},
        {"64 digits", TEXT("1234567890123456789012345678901234567890123456789012345678901234"), NULL, OK},
        {"largest double", TEXT("1.7976931348623157e308"), NULL, OK},
        {"a number that underflows", TEXT("1e-999"), NULL, OK},
        {"minus zero", TEXT("-0"), NULL, OK},
        {"every part of a number", TEXT("[-10.25E+2,0e0,0.5e-1]"), NULL, OK},
        {"DEL and raw UTF-8", TEXT("\"\x7F\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\""), NULL, OK},
    };
    RUN(k_cases);
}

/* What both refuse, with the parser's message and the place the scan names: the first byte that does not fit, or the
   first byte of a word, an escape or a character that does not. */
static void
test_refused_by_both(void) {
    static const json_case k_cases[] = {
        {"nothing", TEXT(""), "unexpected end of input", BAD_AT(0U)},
        {"white space alone", TEXT("  \n"), "unexpected end of input", BAD_AT(3U)},
        {"form feed as white space", TEXT("\f1"), "unexpected character", BAD_AT(0U)},
        {"bytes after a value", TEXT("{\"a\":1} x"), "trailing content after JSON value", BAD_AT(8U)},
        {"two values", TEXT("1 2"), "trailing content after JSON value", BAD_AT(2U)},
        {"half a word", TEXT("[tru]"), "unexpected character", BAD_AT(1U)},
        {"a word run on", TEXT("nullx"), "trailing content after JSON value", BAD_AT(4U)},
        {"capital letters", TEXT("True"), "unexpected character", BAD_AT(0U)},
        {"leading zero", TEXT("01"), "invalid number (leading zero)", BAD_AT(1U)},
        {"minus alone", TEXT("-"), "invalid number", BAD_AT(1U)},
        {"plus sign", TEXT("+1"), "unexpected character", BAD_AT(0U)},
        {"no digit before the point", TEXT(".5"), "unexpected character", BAD_AT(0U)},
        {"no digit after the point", TEXT("[1.]"), "invalid number (fraction)", BAD_AT(3U)},
        {"no digit in the exponent", TEXT("1e+"), "invalid number (exponent)", BAD_AT(3U)},
        {"hexadecimal", TEXT("0x10"), "trailing content after JSON value", BAD_AT(1U)},
        {"decimal comma", TEXT("1,5"), "trailing content after JSON value", BAD_AT(1U)},
        {"comma before ]", TEXT("[1,]"), "unexpected character", BAD_AT(3U)},
        {"comma before }", TEXT("{\"a\":1,}"), "expected string", BAD_AT(7U)},
        {"comma first", TEXT("[,1]"), "unexpected character", BAD_AT(1U)},
        {"no comma in an array", TEXT("[1 2]"), "expected ',' or ']'", BAD_AT(3U)},
        {"no comma in an object", TEXT("{\"a\":1 \"b\":2}"), "expected ',' or '}'", BAD_AT(7U)},
        {"array closed as an object", TEXT("[1}"), "expected ',' or ']'", BAD_AT(2U)},
        {"object closed as an array", TEXT("{\"a\":1]"), "expected ',' or '}'", BAD_AT(6U)},
        {"no colon", TEXT("{\"a\" 1}"), "expected ':'", BAD_AT(5U)},
        {"no value", TEXT("{\"a\":}"), "unexpected character", BAD_AT(5U)},
        {"a name that is no text", TEXT("{1:2}"), "expected string", BAD_AT(1U)},
        {"a comment", TEXT("[/**/]"), "unexpected character", BAD_AT(1U)},
        {"closing bracket alone", TEXT("]"), "unexpected character", BAD_AT(0U)},
        {"line feed in a text", TEXT("\"a\nb\""), "control character in string", BAD_AT(2U)},
        {"unknown escape", TEXT("\"a\\x\""), "bad escape", BAD_AT(2U)},
        {"three hexadecimal digits", TEXT("\"\\u12g4\""), "bad \\u escape", BAD_AT(1U)},
        {"escape at the end", TEXT("\"\\"), "truncated escape", BAD_AT(1U)},
        {"high surrogate, then half an escape", TEXT("\"\\ud83d\\ude0\""), "bad \\u escape", BAD_AT(7U)},
        {"stray continuation byte", TEXT("\"a\x80\""), "invalid UTF-8 in string", BAD_AT(2U)},
        {"overlong form", TEXT("\"\xC0\xAF\""), "invalid UTF-8 in string", BAD_AT(1U)},
        {"overlong form of three bytes", TEXT("\"\xE0\x80\xAF\""), "invalid UTF-8 in string", BAD_AT(1U)},
        {"surrogate written as UTF-8", TEXT("\"\xED\xA0\x80\""), "invalid UTF-8 in string", BAD_AT(1U)},
        {"past the last character", TEXT("\"\xF4\x90\x80\x80\""), "invalid UTF-8 in string", BAD_AT(1U)},
        {"a character cut short", TEXT("\"\xE2\x82\""), "invalid UTF-8 in string", BAD_AT(1U)},
        {"Latin-1 in a name", TEXT("{\"\xE9\":1}"), "invalid UTF-8 in string", BAD_AT(2U)},
    };
    RUN(k_cases);
}

/* What the parser makes of the texts above whose reading could change without a refusal. */
static void
test_strict_values(void) {
    dsd_json_node* root = NULL;
    assert(dsd_json_parse("{\"uid\":1,\"\\u0075id\":2,\"high\":\"\\ud800x\",\"low\":\"\\udc00\","
                          "\"swapped\":\"\\ude00\\ud83d\",\"pair\":\"\\ud83d\\ude00\",\"tiny\":1e-999}",
                          &root, NULL, 0U)
           == 0);
    /* Of two equal names the parser keeps both and finds the first. */
    int64_t uid = 0;
    assert(root->count == 7U && strcmp(root->keys[1], "uid") == 0);
    assert(dsd_json_as_i64(dsd_json_obj_get(root, "uid"), &uid) == 0 && uid == 1);
    assert(strcmp(dsd_json_as_str(dsd_json_obj_get(root, "high")), "\xEF\xBF\xBDx") == 0);
    assert(strcmp(dsd_json_as_str(dsd_json_obj_get(root, "low")), "\xEF\xBF\xBD") == 0);
    assert(strcmp(dsd_json_as_str(dsd_json_obj_get(root, "swapped")), "\xEF\xBF\xBD\xEF\xBF\xBD") == 0);
    assert(strcmp(dsd_json_as_str(dsd_json_obj_get(root, "pair")), "\xF0\x9F\x98\x80") == 0);
    double tiny = 1.0;
    assert(dsd_json_as_double(dsd_json_obj_get(root, "tiny"), &tiny) == 0 && tiny < 1e-300 && tiny > -1e-300);
    dsd_json_free(root);
}

/* The parser's numbers go through strtod(), so where the decimal point is a comma it refuses a fraction (the program
   keeps LC_NUMERIC "C"). The scan converts nothing and is the same everywhere. */
static void
test_comma_locale(void) {
    if (dsd_test_use_comma_numeric_locale() == NULL) {
        printf("no locale with a decimal comma is installed: that case is skipped\n");
        return;
    }
    static const json_case k_cases[] = {
        {"a fraction where the comma is the decimal point", TEXT("[1.5]"), "number out of range", OK},
        {"a whole number there", TEXT("[15e1]"), NULL, OK},
        {"a decimal comma there", TEXT("1,5"), "trailing content after JSON value", BAD_AT(1U)},
    };
    RUN(k_cases);
    (void)setlocale(LC_NUMERIC, "C");
}

/*============================================================================
 * Every cut and every changed byte of one document
 *============================================================================*/

static const char k_document[] = "{\"uid\":\"a\\u00e9\\ud83d\\ude00\\n\",\"n\":[-10.25e+3,0,1E5],\n\t\"\\u0075id\" : "
                                 "{\"\":[],\"e\":{}},\"\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\":[true,false,null]}";

/* Every shorter piece of the document is refused, by the scan at the cut or at the first byte of what was cut. */
static void
test_every_cut(void) {
    const size_t len = sizeof k_document - 1U;
    check_strict("the whole document", k_document, NULL);
    check_scan("the whole document", k_document, len, OK);
    for (size_t cut = 0U; cut < len; cut++) {
        char* piece = (char*)malloc(cut + 1U);
        assert(piece != NULL);
        DSD_MEMCPY(piece, k_document, cut);
        piece[cut] = '\0';
        dsd_json_node* parsed = NULL;
        assert(dsd_json_parse(piece, &parsed, NULL, 0U) == -1 && parsed == NULL);
        dsd_json_span_node* root = NULL;
        dsd_json_scan_error err;
        assert(dsd_json_scan(piece, cut, &k_wide, &root, &err) == -1 && root == NULL);
        assert(err.code == DSD_JSON_SCAN_GRAMMAR && err.at <= cut && cut - err.at < 6U);
        free(piece);
    }
}

/* The scan may accept a text the parser refuses for one of these only. */
static int
only_strict_refuses(const char* err) {
    return strcmp(err, "NUL in string") == 0 || strcmp(err, "number out of range") == 0
           || strcmp(err, "number too long") == 0;
}

static void
check_agreement(const char* text) {
    dsd_json_node* parsed = NULL;
    dsd_json_span_node* root = NULL;
    char err[96] = "";
    const size_t len = strlen(text);
    const int strict = dsd_json_parse(text, &parsed, err, sizeof err);
    const int scan = dsd_json_scan(text, len, &k_wide, &root, NULL);
    if (scan == 0) {
        dsd_test_json_check_spans(text, len, root);
    }
    if (strict == 0) {
        assert(scan == 0);
        dsd_test_json_check_same(text, parsed, root);
    } else if (scan == 0 && !only_strict_refuses(err)) {
        fail_case(text, "the parser alone", err);
    }
    dsd_json_free(parsed);
    dsd_json_scan_free(root);
}

static void
test_every_changed_byte(void) {
    char text[sizeof k_document];
    for (size_t at = 0U; at < sizeof k_document - 1U; at++) {
        for (int byte = 1; byte <= 0xFF; byte++) {
            DSD_MEMCPY(text, k_document, sizeof text);
            text[at] = (char)byte;
            check_agreement(text);
        }
    }
}

/*============================================================================
 * What a scan returns
 *============================================================================*/

static dsd_json_span_node*
scan_ok(const char* text, size_t len) {
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err;
    if (dsd_json_scan(text, len, &k_wide, &root, &err) != 0) {
        fail_case("a text that must scan", "the scan", err.what);
    }
    assert(root != NULL);
    return root;
}

static void
assert_span(const char* text, size_t start, size_t end, const char* want) {
    assert(end - start == strlen(want) && memcmp(text + start, want, end - start) == 0);
}

/* Offsets count from the first byte of the text, a byte order mark included; quotes and brackets are in the span. */
static void
test_spans(void) {
    static const char k_text[] = "\xEF\xBB\xBF { \"a\\n\" : [ 1 , \"x\\\"y\" ] , \"\" : { } , \"c\":-0.50 } ";
    dsd_json_span_node* root = scan_ok(k_text, sizeof k_text - 1U);
    assert(root->type == DSD_JSON_OBJECT && root->nodes == 6U && root->start == 4U);
    assert(root->end == sizeof k_text - 2U && root->name_start == 0U && root->name_end == 0U);
    assert(dsd_json_span_next(root, root) == NULL);

    const dsd_json_span_node* a = dsd_json_span_first(root);
    assert(a->type == DSD_JSON_ARRAY && a->nodes == 3U);
    assert_span(k_text, a->name_start, a->name_end, "\"a\\n\"");
    assert_span(k_text, a->start, a->end, "[ 1 , \"x\\\"y\" ]");
    const dsd_json_span_node* one = dsd_json_span_first(a);
    assert(one->type == DSD_JSON_NUMBER && dsd_json_span_first(one) == NULL);
    assert_span(k_text, one->start, one->end, "1");
    const dsd_json_span_node* xy = dsd_json_span_next(a, one);
    assert(xy->type == DSD_JSON_STRING && dsd_json_span_next(a, xy) == NULL);
    assert_span(k_text, xy->start, xy->end, "\"x\\\"y\"");

    const dsd_json_span_node* b = dsd_json_span_next(root, a);
    assert(b->type == DSD_JSON_OBJECT && b->nodes == 1U && dsd_json_span_first(b) == NULL);
    assert_span(k_text, b->name_start, b->name_end, "\"\"");
    assert_span(k_text, b->start, b->end, "{ }");
    const dsd_json_span_node* c = dsd_json_span_next(root, b);
    assert_span(k_text, c->start, c->end, "-0.50");
    assert(dsd_json_span_next(root, c) == NULL);
    dsd_json_scan_free(root);

    static const char k_words[] = "[null,true,false]";
    root = scan_ok(k_words, sizeof k_words - 1U);
    assert(root[1].type == DSD_JSON_NULL && root[2].type == DSD_JSON_BOOL && root[3].type == DSD_JSON_BOOL);
    dsd_json_scan_free(root);
}

/*============================================================================
 * Names
 *============================================================================*/

/* Whether the only member of @p text, in its own spelling, is called the @p len bytes at @p name. */
static int
named(const char* text, const char* name, size_t len) {
    dsd_json_span_node* root = scan_ok(text, strlen(text));
    const dsd_json_span_node* member = dsd_json_span_first(root);
    const int same = dsd_json_span_name_is(text, member, name, len);
    assert(dsd_json_span_member(text, root, name, len) == (same ? member : NULL));
    dsd_json_scan_free(root);
    return same;
}

static void
test_names(void) {
    assert(named("{\"uid\":1}", TEXT("uid")));
    assert(named("{\"\\u0075i\\u0064\":1}", TEXT("uid")));
    assert(!named("{\"uid\":1}", TEXT("ui")));
    assert(!named("{\"uid\":1}", TEXT("uidx")));
    assert(!named("{\"uid\":1}", TEXT("Uid")));
    assert(!named("{\"ui\\u0064\":1}", TEXT("ui")));
    assert(named("{\"\":1}", TEXT("")));
    assert(!named("{\"\":1}", TEXT("\0")));
    assert(!named("{\"a\":1}", TEXT("")));
    assert(named("{\"\\\"\\\\\\/\\b\\f\\n\\r\\t\":1}", TEXT("\"\\/\b\f\n\r\t")));
    /* A NUL ends nothing. */
    assert(named("{\"a\\u0000b\":1}", TEXT("a\0b")));
    assert(!named("{\"a\\u0000b\":1}", TEXT("a")));
    assert(!named("{\"a\\u0000b\":1}", TEXT("a\0c")));
    /* Characters of two, three and four bytes, raw and escaped. */
    assert(named("{\"\\u00E9\\u20ac\\ud83d\\uDE00\":1}", TEXT("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80")));
    assert(named("{\"\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\":1}", TEXT("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80")));
    assert(!named("{\"\\u20ac\":1}", TEXT("\xE2\x82")));
    /* Half a pair is itself, in the three bytes its number would take, and neither U+FFFD nor the other half. */
    assert(named("{\"\\ud800x\":1}", TEXT("\xED\xA0\x80x")));
    assert(!named("{\"\\ud800x\":1}", TEXT("\xEF\xBF\xBDx")));
    assert(!named("{\"\\udc00\":1}", TEXT("\xED\xA0\x80")));
}

static void
test_last_of_equal_names(void) {
    static const char k_text[] = "{\"uid\":1,\"in\":{\"uid\":2},\"\\u0075id\":3,\"x\":[{\"uid\":4}]}";
    dsd_json_span_node* root = scan_ok(k_text, sizeof k_text - 1U);
    /* All four members are there; the lookup looks at the object's own members only. */
    assert(root->nodes == 8U);
    const dsd_json_span_node* uid = dsd_json_span_member(k_text, root, TEXT("uid"));
    assert(uid != NULL);
    assert_span(k_text, uid->start, uid->end, "3");
    const dsd_json_span_node* in = dsd_json_span_member(k_text, root, TEXT("in"));
    uid = dsd_json_span_member(k_text, in, TEXT("uid"));
    assert(uid != NULL);
    assert_span(k_text, uid->start, uid->end, "2");
    assert(dsd_json_span_member(k_text, root, TEXT("absent")) == NULL);

    /* What is no object has no members, and what is no member no name. */
    const dsd_json_span_node* x = dsd_json_span_member(k_text, root, TEXT("x"));
    assert(x != NULL && dsd_json_span_member(k_text, x, TEXT("uid")) == NULL);
    assert(dsd_json_span_member(k_text, uid, TEXT("uid")) == NULL);
    assert(!dsd_json_span_name_is(k_text, root, TEXT("")));
    assert(!dsd_json_span_name_is(k_text, dsd_json_span_first(x), TEXT("")));
    dsd_json_scan_free(root);
}

/*============================================================================
 * Limits, memory and wrong calls
 *============================================================================*/

static dsd_json_scan_code
scan_code(const char* text, size_t len, dsd_json_limits limits, size_t* at) {
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err;
    const int rc = dsd_json_scan(text, len, &limits, &root, &err);
    assert((rc == 0) == (err.code == DSD_JSON_SCAN_OK) && (rc == 0) == (root != NULL));
    dsd_json_scan_free(root);
    *at = err.at;
    return err.code;
}

static void
test_scan_limits(void) {
    size_t at = 0U;
    /* The byte limit is on the whole text and comes first: nothing of a longer one is read. */
    assert(scan_code(TEXT(" [1] "), (dsd_json_limits){5U, 9U, 9}, &at) == DSD_JSON_SCAN_OK);
    assert(scan_code(TEXT(" [1] "), (dsd_json_limits){4U, 9U, 9}, &at) == DSD_JSON_SCAN_LIMIT && at == 4U);
    assert(scan_code(TEXT("xxxxx"), (dsd_json_limits){4U, 9U, 9}, &at) == DSD_JSON_SCAN_LIMIT && at == 4U);
    /* A length C cannot measure is over it too, whatever the caller allows, and nothing is read. */
    const dsd_json_limits all = {SIZE_MAX, 9U, 9};
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err;
    assert(dsd_json_scan("x", (size_t)PTRDIFF_MAX + 1U, &all, &root, &err) == -1 && root == NULL);
    assert(err.code == DSD_JSON_SCAN_LIMIT && err.at == (size_t)PTRDIFF_MAX);
    /* Nodes: the root, each element and each member's value. A name is none. */
    assert(scan_code(TEXT("{\"a\":[1,2]}"), (dsd_json_limits){99U, 4U, 9}, &at) == DSD_JSON_SCAN_OK);
    assert(scan_code(TEXT("{\"a\":[1,2]}"), (dsd_json_limits){99U, 3U, 9}, &at) == DSD_JSON_SCAN_LIMIT && at == 8U);
    assert(scan_code(TEXT("1"), (dsd_json_limits){99U, 0U, 9}, &at) == DSD_JSON_SCAN_LIMIT && at == 0U);
    /* Depth: what is open at once, not what has been opened. */
    assert(scan_code(TEXT("[[],{},[]]"), (dsd_json_limits){99U, 9U, 2}, &at) == DSD_JSON_SCAN_OK);
    assert(scan_code(TEXT("[[],{\"a\":[]}]"), (dsd_json_limits){99U, 9U, 2}, &at) == DSD_JSON_SCAN_LIMIT && at == 9U);
    assert(scan_code(TEXT("1"), (dsd_json_limits){99U, 9U, 0}, &at) == DSD_JSON_SCAN_OK);
    assert(scan_code(TEXT("[]"), (dsd_json_limits){99U, 9U, 0}, &at) == DSD_JSON_SCAN_LIMIT && at == 0U);
    /* A text that is wrong before it is too large is wrong. */
    assert(scan_code(TEXT("[x,[]]"), (dsd_json_limits){99U, 2U, 1}, &at) == DSD_JSON_SCAN_GRAMMAR && at == 1U);
}

/* @p count times @p unit, then @p tail. */
static char*
repeated(const char* unit, size_t count, const char* tail, size_t* len) {
    const size_t n = strlen(unit);
    const size_t t = strlen(tail);
    char* text = (char*)malloc((n * count) + t + 1U);
    assert(text != NULL);
    for (size_t i = 0U; i < count; i++) {
        DSD_MEMCPY(text + (i * n), unit, n);
    }
    DSD_MEMCPY(text + (n * count), tail, t + 1U);
    *len = (n * count) + t;
    return text;
}

/* The parser's own limits, met by both; the scan's come from its caller. */
static void
test_parser_limits(void) {
    size_t len = 0U;
    char text[(2 * DSD_JSON_MAX_DEPTH) + 3];
    DSD_MEMSET(text, '[', sizeof text);
    DSD_MEMSET(text + DSD_JSON_MAX_DEPTH, ']', DSD_JSON_MAX_DEPTH);
    text[sizeof text - 3U] = '\0';
    check_strict("32 arrays deep", text, NULL);
    check_scan("32 arrays deep", text, strlen(text), OK);
    DSD_MEMSET(text, '[', DSD_JSON_MAX_DEPTH + 1);
    DSD_MEMSET(text + DSD_JSON_MAX_DEPTH + 1, ']', DSD_JSON_MAX_DEPTH + 1);
    text[sizeof text - 1U] = '\0';
    check_strict("33 arrays deep", text, "nesting too deep");
    check_scan("33 arrays deep", text, strlen(text), DSD_JSON_SCAN_LIMIT, DSD_JSON_MAX_DEPTH);

    char* wide = repeated("[],", DSD_JSON_MAX_NODES - 1, "0]", &len);
    wide[1] = '0'; /* [0,[],[],...,0]: the array and 4,096 elements */
    check_strict("one node too many", wide, "document too large");
    check_scan("one node too many for the parser", wide, len, OK);
    free(wide);
}

/* The largest text a store may hold. A step that grew with what came before would take hours here. */
static void
test_large(void) {
    size_t len = 0U;
    size_t at = 0U;
    const size_t members = 999999U;
    char* text = repeated("\"n\":12345678,", members, "}", &len);
    /* The first member becomes {"":12345678 and the last loses its comma. */
    text[0] = '{';
    text[1] = '"';
    text[2] = '"';
    text[len - 2U] = ' ';
    dsd_json_span_node* root = scan_ok(text, len);
    assert(root->nodes == members + 1U);
    const dsd_json_span_node* last = dsd_json_span_member(text, root, TEXT("n"));
    assert(last == root + members);
    dsd_json_scan_free(root);
    assert(scan_code(text, len, (dsd_json_limits){len, members, 1}, &at) == DSD_JSON_SCAN_LIMIT);
    free(text);

    /* As deep as it is long: the scan does not call itself, so only its caller's limit ends this. */
    const size_t depth = 1000000U;
    char* deep = repeated("[", depth, "", &len);
    assert(scan_code(deep, len, (dsd_json_limits){len, depth, 2000000}, &at) == DSD_JSON_SCAN_GRAMMAR && at == len);
    assert(scan_code(deep, len, k_wide, &at) == DSD_JSON_SCAN_LIMIT && at == DSD_JSON_MAX_DEPTH);
    free(deep);
}

static void
test_no_memory(void) {
    size_t len = 0U;
    char* text = repeated("[0],", 200U, "\"text\",{\"name\":1}]", &len);
    DSD_MEMCPY(text, "[0 ", 3U); /* the first [0] becomes the first element of an array around the rest */

    long refused = 0;
    for (int done = 0; !done; refused++) {
        dsd_json_node* parsed = NULL;
        char err[96] = "";
        dsd_json_test_alloc_fail_after(refused);
        done = (dsd_json_parse(text, &parsed, err, sizeof err) == 0);
        dsd_json_test_alloc_fail_after(-1);
        assert(done == (parsed != NULL) && (done || strcmp(err, "out of memory") == 0));
        dsd_json_free(parsed);
    }
    assert(refused > 800); /* each value, name and list of its own */

    refused = 0;
    for (int done = 0; !done; refused++) {
        dsd_json_span_node* root = NULL;
        dsd_json_scan_error err;
        dsd_json_test_alloc_fail_after(refused);
        done = (dsd_json_scan(text, len, &k_wide, &root, &err) == 0);
        dsd_json_test_alloc_fail_after(-1);
        assert(done == (root != NULL) && (done || err.code == DSD_JSON_SCAN_MEMORY));
        dsd_json_scan_free(root);
    }
    assert(refused > 1 && refused < 10); /* one block, grown a few times */
    free(text);
}

static void
test_wrong_calls(void) {
    dsd_json_span_node* root = NULL;
    dsd_json_scan_error err;
    assert(dsd_json_scan(NULL, 0U, &k_wide, &root, &err) == -1 && err.code == DSD_JSON_SCAN_ARGUMENT);
    assert(dsd_json_scan("1", 1U, NULL, &root, &err) == -1 && err.code == DSD_JSON_SCAN_ARGUMENT);
    assert(dsd_json_scan("1", 1U, &k_wide, NULL, &err) == -1 && err.code == DSD_JSON_SCAN_ARGUMENT);
    assert(dsd_json_scan("x", 1U, &k_wide, &root, NULL) == -1 && root == NULL);
    dsd_json_scan_free(NULL);

    dsd_json_node* parsed = NULL;
    assert(dsd_json_parse(NULL, &parsed, NULL, 0U) == -1 && dsd_json_parse("1", NULL, NULL, 0U) == -1);
}

int
main(void) {
    test_differences();
    test_accepted_by_both();
    test_refused_by_both();
    test_strict_values();
    test_comma_locale();
    test_every_cut();
    test_every_changed_byte();
    test_spans();
    test_names();
    test_last_of_equal_names();
    test_scan_limits();
    test_parser_limits();
    test_large();
    test_no_memory();
    test_wrong_calls();
    printf("json scan tests passed\n");
    return 0;
}
