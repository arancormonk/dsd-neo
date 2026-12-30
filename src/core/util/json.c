// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Implementation of the small JSON writer, parser and scan declared in json.h.
 *
 * Built without fast-math (src/core/CMakeLists.txt): the writer's isfinite() and
 * the parser's overflow check must see real infinities and NaNs. A telemetry
 * value comes from fast-math code, so it passes through dsd_fp_opaque_d() first
 * (docs/code_map.md, "Fast-math and non-finite values").
 */

#include <dsd-neo/core/json.h>

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/fp_opaque.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*============================================================================
 * Allocation
 *============================================================================*/

#ifdef DSD_NEO_TEST_HOOKS
static long json_alloc_fail_after = -1;

void
dsd_json_test_alloc_fail_after(long successful) {
    json_alloc_fail_after = successful;
}
#endif

/* Nonzero when a test wants the next allocation to fail. */
static int
json_alloc_refused(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (json_alloc_fail_after == 0) {
        return 1;
    }
    if (json_alloc_fail_after > 0) {
        json_alloc_fail_after--;
    }
#endif
    return 0;
}

static void*
json_malloc(size_t bytes) {
    return json_alloc_refused() ? NULL : malloc(bytes);
}

static void*
json_realloc(void* ptr, size_t bytes) {
    return json_alloc_refused() ? NULL : realloc(ptr, bytes);
}

/*============================================================================
 * Growable buffer
 *============================================================================*/

void
dsd_json_buf_init(dsd_json_buf* b) {
    if (b == NULL) {
        return;
    }
    b->data = NULL;
    b->len = 0U;
    b->cap = 0U;
    b->oom = 0;
}

void
dsd_json_buf_free(dsd_json_buf* b) {
    if (b == NULL) {
        return;
    }
    if (b->data != NULL) {
        /* Request buffers can hold key material; every buffer is wiped before its storage goes back. */
        DSD_SECURE_ZERO(b->data, b->cap);
        free(b->data);
    }
    dsd_json_buf_init(b);
}

void
dsd_json_buf_reset(dsd_json_buf* b) {
    if (b == NULL) {
        return;
    }
    b->len = 0U;
    b->oom = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

void
dsd_json_buf_consume(dsd_json_buf* b, size_t n) {
    if (b == NULL || b->data == NULL || n == 0U) {
        return;
    }
    /* The consumed bytes are wiped, not left behind: a request line can carry key material. */
    if (n >= b->len) {
        DSD_SECURE_ZERO(b->data, b->len);
        b->len = 0U;
        b->data[0] = '\0';
        return;
    }
    const size_t rest = b->len - n;
    DSD_MEMMOVE(b->data, b->data + n, rest);
    DSD_SECURE_ZERO(b->data + rest, n);
    b->len = rest;
    b->data[rest] = '\0';
}

int
dsd_json_buf_reserve(dsd_json_buf* b, size_t extra) {
    if (b == NULL || b->oom) {
        return -1;
    }
    if (extra > ((size_t)-1) - b->len - 1U) {
        b->oom = 1;
        return -1;
    }
    const size_t need = b->len + extra + 1U; /* +1 for the NUL terminator */
    if (need <= b->cap && b->data != NULL) {
        return 0;
    }
    size_t cap = (b->cap == 0U) ? 256U : b->cap;
    while (cap < need) {
        if (cap > ((size_t)-1) / 2U) {
            b->oom = 1;
            return -1;
        }
        cap *= 2U;
    }
    /* Not realloc(): the old block is wiped before it is freed. */
    char* grown = (char*)json_malloc(cap);
    if (grown == NULL) {
        b->oom = 1;
        return -1;
    }
    if (b->data != NULL) {
        DSD_MEMCPY(grown, b->data, b->len + 1U);
        DSD_SECURE_ZERO(b->data, b->cap);
        free(b->data);
    } else {
        grown[0] = '\0';
    }
    b->data = grown;
    b->cap = cap;
    return 0;
}

int
dsd_json_buf_append(dsd_json_buf* b, const char* data, size_t n) {
    if (b == NULL || (data == NULL && n != 0U)) {
        return -1;
    }
    if (n == 0U) {
        return 0;
    }
    if (dsd_json_buf_reserve(b, n) != 0) {
        return -1;
    }
    DSD_MEMCPY(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

int
dsd_json_buf_puts(dsd_json_buf* b, const char* s) {
    if (s == NULL) {
        return -1;
    }
    return dsd_json_buf_append(b, s, strlen(s));
}

int
dsd_json_buf_putc(dsd_json_buf* b, char c) {
    if (dsd_json_buf_reserve(b, 1U) != 0) {
        return -1;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return 0;
}

/*============================================================================
 * UTF-8 and escaping
 *============================================================================*/

/* For a UTF-8 lead byte: the sequence length and the range the byte after it must fall in (RFC 3629: no overlongs,
 * no surrogates, nothing above U+10FFFF); 0 when the byte cannot lead a sequence. */
static size_t
json_utf8_lead(unsigned char c, unsigned char* lo, unsigned char* hi) {
    *lo = 0x80U;
    *hi = 0xBFU;
    if (c >= 0xC2U && c <= 0xDFU) {
        return 2U;
    }
    if (c >= 0xE0U && c <= 0xEFU) {
        *lo = (c == 0xE0U) ? 0xA0U : 0x80U;
        *hi = (c == 0xEDU) ? 0x9FU : 0xBFU;
        return 3U;
    }
    if (c >= 0xF0U && c <= 0xF4U) {
        *lo = (c == 0xF0U) ? 0x90U : 0x80U;
        *hi = (c == 0xF4U) ? 0x8FU : 0xBFU;
        return 4U;
    }
    return 0U;
}

/* Length of the well-formed UTF-8 sequence at p, or 0 when the bytes there are not one. */
static size_t
json_utf8_seq_len(const unsigned char* p, const unsigned char* end) {
    if (p >= end) {
        return 0U;
    }
    if (p[0] < 0x80U) {
        return 1U;
    }
    unsigned char lo = 0U;
    unsigned char hi = 0U;
    const size_t seq = json_utf8_lead(p[0], &lo, &hi);
    if (seq == 0U || (size_t)(end - p) < seq || p[1] < lo || p[1] > hi) {
        return 0U;
    }
    for (size_t i = 2U; i < seq; i++) {
        if ((p[i] & 0xC0U) != 0x80U) {
            return 0U;
        }
    }
    return seq;
}

static int
json_append_u_escape(dsd_json_buf* b, unsigned int cp) {
    static const char hex[] = "0123456789ABCDEF";
    char esc[6] = {'\\', 'u', hex[(cp >> 12) & 0xFU], hex[(cp >> 8) & 0xFU], hex[(cp >> 4) & 0xFU], hex[cp & 0xFU]};
    return dsd_json_buf_append(b, esc, sizeof esc);
}

static const char*
json_short_escape(unsigned char c) {
    switch (c) {
        case '"': return "\\\"";
        case '\\': return "\\\\";
        case '\b': return "\\b";
        case '\f': return "\\f";
        case '\n': return "\\n";
        case '\r': return "\\r";
        case '\t': return "\\t";
        default: return NULL;
    }
}

/* Append the multibyte character at p, or U+FFFD for a byte that does not start one; *used gets the bytes read. */
static int
json_escape_multibyte(dsd_json_buf* b, const unsigned char* p, const unsigned char* end, size_t* used) {
    const size_t seq = json_utf8_seq_len(p, end);
    if (seq == 0U) {
        /* Not UTF-8 (off-air bytes, a Latin-1 CSV): U+FFFD keeps the line valid. */
        *used = 1U;
        return dsd_json_buf_append(b, "\xEF\xBF\xBD", 3U);
    }
    *used = seq;
    if (seq == 3U && p[0] == 0xE2U && p[1] == 0x80U && (p[2] == 0xA8U || p[2] == 0xA9U)) {
        /* U+2028/U+2029 end a line for some JSON readers. */
        return json_append_u_escape(b, 0x2000U | ((unsigned int)p[2] & 0x3FU));
    }
    return dsd_json_buf_append(b, (const char*)p, seq);
}

/* Append the escaped form of the character at p; *used gets the bytes read. */
static int
json_escape_char(dsd_json_buf* b, const unsigned char* p, const unsigned char* end, size_t* used) {
    const unsigned char c = *p;
    const char* short_esc = json_short_escape(c);
    *used = 1U;
    if (short_esc != NULL) {
        return dsd_json_buf_append(b, short_esc, 2U);
    }
    if (c < 0x20U || c == 0x7FU) {
        return json_append_u_escape(b, c);
    }
    if (c < 0x80U) {
        return dsd_json_buf_putc(b, (char)c);
    }
    return json_escape_multibyte(b, p, end, used);
}

int
dsd_json_buf_append_escaped(dsd_json_buf* b, const char* v) {
    return dsd_json_buf_append_escaped_n(b, v, v != NULL ? strlen(v) : 0U);
}

int
dsd_json_buf_append_escaped_n(dsd_json_buf* b, const char* v, size_t n) {
    if (b == NULL) {
        return -1;
    }
    if (v == NULL) {
        return 0;
    }
    const unsigned char* p = (const unsigned char*)v;
    const unsigned char* end = p + n;
    while (p < end) {
        size_t used = 0U;
        if (json_escape_char(b, p, end, &used) != 0) {
            return -1;
        }
        p += used;
    }
    return 0;
}

/*============================================================================
 * Writer
 *============================================================================*/

void
dsd_json_writer_init(dsd_json_writer* w, dsd_json_buf* buf) {
    if (w == NULL) {
        return;
    }
    DSD_MEMSET(w, 0, sizeof(*w));
    w->buf = buf;
    w->first[0] = 1U;
}

int
dsd_json_writer_failed(const dsd_json_writer* w) {
    return (w == NULL) || w->failed || w->buf == NULL || w->buf->oom;
}

static int
json_writer_fail(dsd_json_writer* w) {
    if (w != NULL) {
        w->failed = 1;
    }
    return -1;
}

static int
json_writer_putc(dsd_json_writer* w, char c) {
    if (dsd_json_writer_failed(w)) {
        return json_writer_fail(w);
    }
    if (dsd_json_buf_putc(w->buf, c) != 0) {
        return json_writer_fail(w);
    }
    return 0;
}

static int
json_writer_puts(dsd_json_writer* w, const char* s) {
    if (dsd_json_writer_failed(w)) {
        return json_writer_fail(w);
    }
    if (dsd_json_buf_puts(w->buf, s) != 0) {
        return json_writer_fail(w);
    }
    return 0;
}

/* Emit the separator due for a value at the current level. */
static int
json_writer_before_value(dsd_json_writer* w) {
    if (dsd_json_writer_failed(w)) {
        return json_writer_fail(w);
    }
    const int level = w->depth;
    if (level >= DSD_JSON_MAX_DEPTH) {
        return json_writer_fail(w);
    }
    if (w->after_key[level]) {
        w->after_key[level] = 0U;
        return 0;
    }
    if (level > 0 && w->is_obj[level]) {
        /* An object member needs its key first. */
        return json_writer_fail(w);
    }
    if (w->first[level]) {
        w->first[level] = 0U;
        return 0;
    }
    if (level == 0) {
        /* A second top-level value would not be a single JSON document. */
        return json_writer_fail(w);
    }
    return json_writer_putc(w, ',');
}

int
dsd_json_key(dsd_json_writer* w, const char* key) {
    if (dsd_json_writer_failed(w) || key == NULL) {
        return json_writer_fail(w);
    }
    const int level = w->depth;
    if (level <= 0 || !w->is_obj[level] || w->after_key[level]) {
        return json_writer_fail(w);
    }
    if (!w->first[level] && json_writer_putc(w, ',') != 0) {
        return -1;
    }
    w->first[level] = 0U;
    if (json_writer_putc(w, '"') != 0) {
        return -1;
    }
    if (dsd_json_buf_append_escaped(w->buf, key) != 0) {
        return json_writer_fail(w);
    }
    if (json_writer_puts(w, "\":") != 0) {
        return -1;
    }
    w->after_key[level] = 1U;
    return 0;
}

static int
json_open(dsd_json_writer* w, char brace, int is_obj) {
    if (w == NULL || w->depth + 1 >= DSD_JSON_MAX_DEPTH) {
        return json_writer_fail(w);
    }
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    if (json_writer_putc(w, brace) != 0) {
        return -1;
    }
    w->depth++;
    w->first[w->depth] = 1U;
    w->is_obj[w->depth] = (unsigned char)(is_obj ? 1 : 0);
    w->after_key[w->depth] = 0U;
    return 0;
}

static int
json_close(dsd_json_writer* w, char brace, int is_obj) {
    if (dsd_json_writer_failed(w) || w->depth <= 0) {
        return json_writer_fail(w);
    }
    if (w->after_key[w->depth] || w->is_obj[w->depth] != (unsigned char)(is_obj ? 1 : 0)) {
        /* A key with no value, or a mismatched close, is malformed. */
        return json_writer_fail(w);
    }
    if (json_writer_putc(w, brace) != 0) {
        return -1;
    }
    w->depth--;
    return 0;
}

int
dsd_json_obj_begin(dsd_json_writer* w) {
    return json_open(w, '{', 1);
}

int
dsd_json_arr_begin(dsd_json_writer* w) {
    return json_open(w, '[', 0);
}

int
dsd_json_obj_end(dsd_json_writer* w) {
    return json_close(w, '}', 1);
}

int
dsd_json_arr_end(dsd_json_writer* w) {
    return json_close(w, ']', 0);
}

int
dsd_json_value_str(dsd_json_writer* w, const char* v) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    if (json_writer_putc(w, '"') != 0) {
        return -1;
    }
    if (dsd_json_buf_append_escaped(w->buf, v) != 0) {
        return json_writer_fail(w);
    }
    return json_writer_putc(w, '"');
}

int
dsd_json_value_strn(dsd_json_writer* w, const char* v, size_t cap) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    if (json_writer_putc(w, '"') != 0) {
        return -1;
    }
    size_t n = 0U;
    if (v != NULL) {
        const char* nul = (const char*)memchr(v, '\0', cap);
        n = (nul != NULL) ? (size_t)(nul - v) : cap;
    }
    if (dsd_json_buf_append_escaped_n(w->buf, v, n) != 0) {
        return json_writer_fail(w);
    }
    return json_writer_putc(w, '"');
}

int
dsd_json_value_i64(dsd_json_writer* w, int64_t v) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    char tmp[32];
    const int n = DSD_SNPRINTF(tmp, sizeof tmp, "%lld", (long long)v);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        return json_writer_fail(w);
    }
    return json_writer_puts(w, tmp);
}

int
dsd_json_value_u64(dsd_json_writer* w, uint64_t v) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    char tmp[32];
    const int n = DSD_SNPRINTF(tmp, sizeof tmp, "%llu", (unsigned long long)v);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        return json_writer_fail(w);
    }
    return json_writer_puts(w, tmp);
}

int
dsd_json_value_u64_str(dsd_json_writer* w, uint64_t v) {
    char tmp[32];
    const int n = DSD_SNPRINTF(tmp, sizeof tmp, "%llu", (unsigned long long)v);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        return json_writer_fail(w);
    }
    return dsd_json_value_str(w, tmp);
}

int
dsd_json_value_double(dsd_json_writer* w, double v) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    if (!isfinite(dsd_fp_opaque_d(v))) {
        return json_writer_puts(w, "null");
    }
    char tmp[40];
    /* 15 significant digits is the most a double holds for every decimal value; "%g" never writes a bare "." or a
       leading "+", and LC_NUMERIC stays "C" in this program (only LC_CTYPE is localized). */
    const int n = DSD_SNPRINTF(tmp, sizeof tmp, "%.15g", v);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        return json_writer_fail(w);
    }
    return json_writer_puts(w, tmp);
}

int
dsd_json_value_bool(dsd_json_writer* w, int v) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    return json_writer_puts(w, v ? "true" : "false");
}

int
dsd_json_value_null(dsd_json_writer* w) {
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    return json_writer_puts(w, "null");
}

int
dsd_json_value_raw(dsd_json_writer* w, const char* raw) {
    if (raw == NULL || raw[0] == '\0') {
        return json_writer_fail(w);
    }
    if (json_writer_before_value(w) != 0) {
        return -1;
    }
    return json_writer_puts(w, raw);
}

int
dsd_json_kv_str(dsd_json_writer* w, const char* key, const char* v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_str(w, v) : -1;
}

int
dsd_json_kv_strn(dsd_json_writer* w, const char* key, const char* v, size_t cap) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_strn(w, v, cap) : -1;
}

int
dsd_json_kv_i64(dsd_json_writer* w, const char* key, int64_t v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_i64(w, v) : -1;
}

int
dsd_json_kv_u64(dsd_json_writer* w, const char* key, uint64_t v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_u64(w, v) : -1;
}

int
dsd_json_kv_u64_str(dsd_json_writer* w, const char* key, uint64_t v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_u64_str(w, v) : -1;
}

int
dsd_json_kv_double(dsd_json_writer* w, const char* key, double v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_double(w, v) : -1;
}

int
dsd_json_kv_bool(dsd_json_writer* w, const char* key, int v) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_bool(w, v) : -1;
}

int
dsd_json_kv_null(dsd_json_writer* w, const char* key) {
    return (dsd_json_key(w, key) == 0) ? dsd_json_value_null(w) : -1;
}

/*============================================================================
 * Parser
 *============================================================================*/

typedef struct {
    const char* p;
    const char* end;
    size_t nodes;
    int depth;
    const char* err;
} json_parse_ctx;

static void
json_set_err(json_parse_ctx* c, const char* msg) {
    if (c->err == NULL) {
        c->err = msg;
    }
}

static void
json_skip_ws(json_parse_ctx* c) {
    while (c->p < c->end) {
        const char ch = *c->p;
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            c->p++;
        } else {
            break;
        }
    }
}

static int
json_hex4(const char* p, unsigned int* out) {
    unsigned int v = 0U;
    for (int i = 0; i < 4; i++) {
        const int d = dsd_hex_nibble_value((unsigned char)p[i]);
        if (d < 0) {
            return -1;
        }
        v = (v << 4) | (unsigned int)d;
    }
    *out = v;
    return 0;
}

/* The UTF-8 form of a code point, half a surrogate pair included (three bytes). Returns its length. */
static size_t
json_utf8_encode(unsigned int cp, char tmp[4]) {
    size_t n;
    if (cp <= 0x7FU) {
        tmp[0] = (char)cp;
        n = 1U;
    } else if (cp <= 0x7FFU) {
        tmp[0] = (char)(0xC0U | (cp >> 6));
        tmp[1] = (char)(0x80U | (cp & 0x3FU));
        n = 2U;
    } else if (cp <= 0xFFFFU) {
        tmp[0] = (char)(0xE0U | (cp >> 12));
        tmp[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        tmp[2] = (char)(0x80U | (cp & 0x3FU));
        n = 3U;
    } else {
        tmp[0] = (char)(0xF0U | (cp >> 18));
        tmp[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
        tmp[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        tmp[3] = (char)(0x80U | (cp & 0x3FU));
        n = 4U;
    }
    return n;
}

/* Read a \uXXXX escape (the "\u" already consumed) into a code point, a surrogate pair into one. A lone surrogate
   stands for itself. */
static int
json_read_u_escape(json_parse_ctx* c, unsigned int* out) {
    unsigned int cp = 0U;
    if (c->end - c->p < 4 || json_hex4(c->p, &cp) != 0) {
        json_set_err(c, "bad \\u escape");
        return -1;
    }
    c->p += 4;
    if (cp >= 0xD800U && cp <= 0xDBFFU) {
        unsigned int lo = 0U;
        if (c->end - c->p >= 6 && c->p[0] == '\\' && c->p[1] == 'u' && json_hex4(c->p + 2, &lo) == 0 && lo >= 0xDC00U
            && lo <= 0xDFFFU) {
            c->p += 6;
            cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
        }
    }
    *out = cp;
    return 0;
}

/* The escape after a backslash (already consumed), as a code point. Returns 0, or -1 with c->err set. */
static int
json_read_escape(json_parse_ctx* c, unsigned int* out) {
    static const char k_from[] = "\"\\/bfnrt";
    static const char k_to[] = "\"\\/\b\f\n\r\t";
    if (c->p >= c->end) {
        json_set_err(c, "truncated escape");
        return -1;
    }
    const char esc = *c->p++;
    const char* hit = (esc != '\0') ? strchr(k_from, esc) : NULL;
    if (hit != NULL) {
        *out = (unsigned char)k_to[hit - k_from];
        return 0;
    }
    if (esc != 'u') {
        json_set_err(c, "bad escape");
        return -1;
    }
    return json_read_u_escape(c, out);
}

/* The parser's escape: its character is appended to @p b. Returns 0, or -1 with c->err set. */
static int
json_parse_escape(json_parse_ctx* c, dsd_json_buf* b) {
    unsigned int cp = 0U;
    if (json_read_escape(c, &cp) != 0) {
        return -1;
    }
    if (cp == 0U) {
        /* Every consumer copies strings as C strings; a NUL would silently cut one short. */
        json_set_err(c, "NUL in string");
        return -1;
    }
    if (cp >= 0xD800U && cp <= 0xDFFFU) {
        cp = 0xFFFDU; /* a lone surrogate is no character */
    }
    char utf8[4];
    const size_t n = json_utf8_encode(cp, utf8);
    if (dsd_json_buf_append(b, utf8, n) != 0) {
        json_set_err(c, "out of memory");
        return -1;
    }
    return 0;
}

/* Length of the unescaped character at c->p: well-formed UTF-8 and not a control character. 0 with c->err set when it
   is not that. */
static size_t
json_plain_char_len(json_parse_ctx* c) {
    if ((unsigned char)*c->p < 0x20U) {
        json_set_err(c, "control character in string");
        return 0U;
    }
    const size_t seq = json_utf8_seq_len((const unsigned char*)c->p, (const unsigned char*)c->end);
    if (seq == 0U) {
        json_set_err(c, "invalid UTF-8 in string");
    }
    return seq;
}

/* The parser's unescaped character: appended to @p b. Returns 0, or -1 with c->err set. */
static int
json_parse_plain_char(json_parse_ctx* c, dsd_json_buf* b) {
    const size_t seq = json_plain_char_len(c);
    if (seq == 0U) {
        return -1;
    }
    if (dsd_json_buf_append(b, c->p, seq) != 0) {
        json_set_err(c, "out of memory");
        return -1;
    }
    c->p += seq;
    return 0;
}

static char*
json_parse_string_raw(json_parse_ctx* c) {
    if (!(c->p < c->end) || *c->p != '"') {
        json_set_err(c, "expected string");
        return NULL;
    }
    c->p++;
    dsd_json_buf b;
    dsd_json_buf_init(&b);
    if (dsd_json_buf_reserve(&b, 0U) != 0) {
        json_set_err(c, "out of memory");
        return NULL;
    }
    while (c->p < c->end) {
        if (*c->p == '"') {
            c->p++;
            /* Detach the storage; the buffer is always NUL-terminated. */
            char* out = b.data;
            b.data = NULL;
            return out;
        }
        int rc = 0;
        if (*c->p == '\\') {
            c->p++;
            rc = json_parse_escape(c, &b);
        } else {
            rc = json_parse_plain_char(c, &b);
        }
        if (rc != 0) {
            dsd_json_buf_free(&b);
            return NULL;
        }
    }
    json_set_err(c, "unterminated string");
    dsd_json_buf_free(&b);
    return NULL;
}

static dsd_json_node* json_parse_value(json_parse_ctx* c);

static dsd_json_node*
json_node_new(json_parse_ctx* c, dsd_json_type type) {
    if (c->nodes >= (size_t)DSD_JSON_MAX_NODES) {
        json_set_err(c, "document too large");
        return NULL;
    }
    dsd_json_node* n = json_alloc_refused() ? NULL : (dsd_json_node*)calloc(1U, sizeof(*n));
    if (n == NULL) {
        json_set_err(c, "out of memory");
        return NULL;
    }
    n->type = type;
    c->nodes++;
    return n;
}

/* Free parser-owned text: request strings and number literals can be key material or a token. */
static void
json_free_text(char* text) {
    if (text != NULL) {
        DSD_SECURE_ZERO(text, strlen(text));
        free(text);
    }
}

static void
json_free_children(dsd_json_node* n) {
    if (n == NULL || n->items == NULL) {
        return;
    }
    for (size_t i = 0U; i < n->count; i++) {
        dsd_json_free(n->items[i]);
        if (n->keys != NULL) {
            json_free_text(n->keys[i]);
        }
    }
    free((void*)n->items);
    free((void*)n->keys);
    n->items = NULL;
    n->keys = NULL;
    n->count = 0U;
}

void
dsd_json_free(dsd_json_node* node) {
    if (node == NULL) {
        return;
    }
    json_free_children(node);
    /* Requests carry keys and tokens as strings or numbers; erase them with the tree. */
    json_free_text(node->string);
    DSD_SECURE_ZERO(node, sizeof(*node));
    free(node);
}

static int
json_push_item(dsd_json_node* container, char* key, dsd_json_node* value) {
    dsd_json_node** items =
        (dsd_json_node**)json_realloc((void*)container->items, (container->count + 1U) * sizeof(*items));
    if (items == NULL) {
        return -1;
    }
    container->items = items;
    if (container->type == DSD_JSON_OBJECT) {
        char** keys = (char**)json_realloc((void*)container->keys, (container->count + 1U) * sizeof(*keys));
        if (keys == NULL) {
            return -1;
        }
        container->keys = keys;
        container->keys[container->count] = key;
    }
    container->items[container->count] = value;
    container->count++;
    return 0;
}

static int
json_enter(json_parse_ctx* c) {
    if (c->depth >= DSD_JSON_MAX_DEPTH) {
        json_set_err(c, "nesting too deep");
        return -1;
    }
    c->depth++;
    return 0;
}

static dsd_json_node*
json_parse_object(json_parse_ctx* c) {
    if (json_enter(c) != 0) {
        return NULL;
    }
    dsd_json_node* obj = json_node_new(c, DSD_JSON_OBJECT);
    if (obj == NULL) {
        return NULL;
    }
    c->p++; /* consume '{' */
    json_skip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        c->depth--;
        return obj;
    }
    for (;;) {
        json_skip_ws(c);
        char* key = json_parse_string_raw(c);
        if (key == NULL) {
            break;
        }
        json_skip_ws(c);
        if (!(c->p < c->end) || *c->p != ':') {
            json_free_text(key);
            json_set_err(c, "expected ':'");
            break;
        }
        c->p++;
        json_skip_ws(c);
        dsd_json_node* value = json_parse_value(c);
        if (value == NULL) {
            json_free_text(key);
            break;
        }
        if (json_push_item(obj, key, value) != 0) {
            json_free_text(key);
            dsd_json_free(value);
            json_set_err(c, "out of memory");
            break;
        }
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            c->depth--;
            return obj;
        }
        json_set_err(c, "expected ',' or '}'");
        break;
    }
    dsd_json_free(obj);
    return NULL;
}

static dsd_json_node*
json_parse_array(json_parse_ctx* c) {
    if (json_enter(c) != 0) {
        return NULL;
    }
    dsd_json_node* arr = json_node_new(c, DSD_JSON_ARRAY);
    if (arr == NULL) {
        return NULL;
    }
    c->p++; /* consume '[' */
    json_skip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        c->p++;
        c->depth--;
        return arr;
    }
    for (;;) {
        json_skip_ws(c);
        dsd_json_node* value = json_parse_value(c);
        if (value == NULL) {
            break;
        }
        if (json_push_item(arr, NULL, value) != 0) {
            dsd_json_free(value);
            json_set_err(c, "out of memory");
            break;
        }
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            c->depth--;
            return arr;
        }
        json_set_err(c, "expected ',' or ']'");
        break;
    }
    dsd_json_free(arr);
    return NULL;
}

static int
json_is_digit(char ch) {
    return ch >= '0' && ch <= '9';
}

/* Advance over a run of digits; nonzero when there was at least one. */
static int
json_skip_digits(json_parse_ctx* c) {
    const char* start = c->p;
    while (c->p < c->end && json_is_digit(*c->p)) {
        c->p++;
    }
    return c->p > start;
}

/* -? (0 | [1-9][0-9]*) */
static int
json_scan_int_part(json_parse_ctx* c) {
    if (c->p < c->end && *c->p == '-') {
        c->p++;
    }
    if (!(c->p < c->end) || !json_is_digit(*c->p)) {
        json_set_err(c, "invalid number");
        return -1;
    }
    if (*c->p != '0') {
        (void)json_skip_digits(c);
        return 0;
    }
    c->p++;
    if (c->p < c->end && json_is_digit(*c->p)) {
        json_set_err(c, "invalid number (leading zero)");
        return -1;
    }
    return 0;
}

/* (\.[0-9]+)? */
static int
json_scan_fraction(json_parse_ctx* c) {
    if (!(c->p < c->end) || *c->p != '.') {
        return 0;
    }
    c->p++;
    if (!json_skip_digits(c)) {
        json_set_err(c, "invalid number (fraction)");
        return -1;
    }
    return 0;
}

/* ([eE][+-]?[0-9]+)? */
static int
json_scan_exponent(json_parse_ctx* c) {
    if (!(c->p < c->end) || (*c->p != 'e' && *c->p != 'E')) {
        return 0;
    }
    c->p++;
    if (c->p < c->end && (*c->p == '-' || *c->p == '+')) {
        c->p++;
    }
    if (!json_skip_digits(c)) {
        json_set_err(c, "invalid number (exponent)");
        return -1;
    }
    return 0;
}

/* RFC 8259 number: -? (0 | [1-9][0-9]*) (\.[0-9]+)? ([eE][+-]?[0-9]+)? */
static int
json_scan_number(json_parse_ctx* c) {
    return (json_scan_int_part(c) == 0 && json_scan_fraction(c) == 0 && json_scan_exponent(c) == 0) ? 0 : -1;
}

static dsd_json_node*
json_parse_number(json_parse_ctx* c) {
    const char* start = c->p;
    if (json_scan_number(c) != 0) {
        return NULL;
    }
    const size_t len = (size_t)(c->p - start);
    if (len > (size_t)DSD_JSON_MAX_NUMBER_LEN) {
        json_set_err(c, "number too long");
        return NULL;
    }
    char* literal = (char*)json_malloc(len + 1U);
    if (literal == NULL) {
        json_set_err(c, "out of memory");
        return NULL;
    }
    DSD_MEMCPY(literal, start, len);
    literal[len] = '\0';
    errno = 0;
    char* end = NULL;
    const double value = strtod(literal, &end);
    if (end != literal + len || !isfinite(value)) {
        json_free_text(literal);
        json_set_err(c, "number out of range");
        return NULL;
    }
    dsd_json_node* n = json_node_new(c, DSD_JSON_NUMBER);
    if (n == NULL) {
        json_free_text(literal);
        return NULL;
    }
    n->number = value;
    n->string = literal;
    return n;
}

static int
json_match_word(json_parse_ctx* c, const char* word) {
    const size_t len = strlen(word);
    if ((size_t)(c->end - c->p) < len || memcmp(c->p, word, len) != 0) {
        return 0;
    }
    c->p += len;
    return 1;
}

static dsd_json_node*
json_parse_value(json_parse_ctx* c) {
    if (!(c->p < c->end)) {
        json_set_err(c, "unexpected end of input");
        return NULL;
    }
    const char ch = *c->p;
    if (ch == '{') {
        return json_parse_object(c);
    }
    if (ch == '[') {
        return json_parse_array(c);
    }
    if (ch == '"') {
        char* s = json_parse_string_raw(c);
        if (s == NULL) {
            return NULL;
        }
        dsd_json_node* n = json_node_new(c, DSD_JSON_STRING);
        if (n == NULL) {
            json_free_text(s);
            return NULL;
        }
        n->string = s;
        return n;
    }
    if (json_match_word(c, "true")) {
        dsd_json_node* n = json_node_new(c, DSD_JSON_BOOL);
        if (n != NULL) {
            n->boolean = 1;
        }
        return n;
    }
    if (json_match_word(c, "false")) {
        return json_node_new(c, DSD_JSON_BOOL);
    }
    if (json_match_word(c, "null")) {
        return json_node_new(c, DSD_JSON_NULL);
    }
    if (ch == '-' || json_is_digit(ch)) {
        return json_parse_number(c);
    }
    json_set_err(c, "unexpected character");
    return NULL;
}

int
dsd_json_parse(const char* text, dsd_json_node** out, char* err, size_t errsz) {
    if (out != NULL) {
        *out = NULL;
    }
    if (text == NULL || out == NULL) {
        return -1;
    }
    json_parse_ctx c;
    c.p = text;
    c.end = text + strlen(text);
    c.nodes = 0U;
    c.depth = 0;
    c.err = NULL;
    json_skip_ws(&c);
    dsd_json_node* root = json_parse_value(&c);
    if (root != NULL) {
        json_skip_ws(&c);
        if (c.p != c.end) {
            json_set_err(&c, "trailing content after JSON value");
            dsd_json_free(root);
            root = NULL;
        }
    }
    if (root == NULL) {
        if (err != NULL && errsz > 0U) {
            DSD_SNPRINTF(err, errsz, "%s", c.err ? c.err : "parse error");
        }
        return -1;
    }
    *out = root;
    return 0;
}

const dsd_json_node*
dsd_json_obj_get(const dsd_json_node* obj, const char* key) {
    if (obj == NULL || obj->type != DSD_JSON_OBJECT || key == NULL || obj->keys == NULL) {
        return NULL;
    }
    for (size_t i = 0U; i < obj->count; i++) {
        if (obj->keys[i] != NULL && strcmp(obj->keys[i], key) == 0) {
            return obj->items[i];
        }
    }
    return NULL;
}

const char*
dsd_json_as_str(const dsd_json_node* n) {
    if (n == NULL || n->type != DSD_JSON_STRING) {
        return NULL;
    }
    return n->string;
}

const char*
dsd_json_as_str_bounded(const dsd_json_node* n, size_t cap) {
    const char* s = dsd_json_as_str(n);
    if (s == NULL || cap == 0U || strlen(s) >= cap) {
        return NULL;
    }
    return s;
}

/* The literal of an integer-valued number node: no fraction, no exponent. */
static const char*
json_integer_literal(const dsd_json_node* n) {
    if (n == NULL || n->type != DSD_JSON_NUMBER || n->string == NULL) {
        return NULL;
    }
    return strpbrk(n->string, ".eE") == NULL ? n->string : NULL;
}

static int
json_all_digits(const char* s, int hex) {
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    for (const char* p = s; *p != '\0'; p++) {
        if (hex ? dsd_hex_nibble_value((unsigned char)*p) < 0 : !json_is_digit(*p)) {
            return 0;
        }
    }
    return 1;
}

int
dsd_json_as_i64(const dsd_json_node* n, int64_t* out) {
    const char* lit = json_integer_literal(n);
    if (lit == NULL || out == NULL) {
        return -1;
    }
    errno = 0;
    char* end = NULL;
    const long long v = strtoll(lit, &end, 10);
    if (errno != 0 || end == lit || end == NULL || *end != '\0') {
        return -1;
    }
    *out = (int64_t)v;
    return 0;
}

int
dsd_json_as_u64(const dsd_json_node* n, uint64_t* out) {
    if (n == NULL || out == NULL) {
        return -1;
    }
    const char* text = NULL;
    int hex = 0;
    if (n->type == DSD_JSON_NUMBER) {
        text = json_integer_literal(n);
    } else if (n->type == DSD_JSON_STRING && n->string != NULL) {
        text = n->string;
        if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
            text += 2;
            hex = 1;
        }
    }
    if (!json_all_digits(text, hex)) {
        return -1;
    }
    uint64_t v = 0U;
    if (hex) {
        if (dsd_parse_hex_u64_n(text, strlen(text), &v) != 0) {
            return -1;
        }
    } else if (dsd_parse_uint64_strict(text, 10, UINT64_MAX, &v) != 0) {
        return -1;
    }
    *out = v;
    return 0;
}

int
dsd_json_as_double(const dsd_json_node* n, double* out) {
    if (n == NULL || out == NULL || n->type != DSD_JSON_NUMBER) {
        return -1;
    }
    *out = n->number; /* finite: the parser refuses anything else */
    return 0;
}

int
dsd_json_as_bool(const dsd_json_node* n, int* out) {
    if (n == NULL || out == NULL) {
        return -1;
    }
    if (n->type == DSD_JSON_BOOL) {
        *out = n->boolean ? 1 : 0;
        return 0;
    }
    int64_t v = 0;
    if (dsd_json_as_i64(n, &v) == 0 && (v == 0 || v == 1)) {
        *out = (int)v;
        return 0;
    }
    return -1;
}

/*============================================================================
 * Scan
 *============================================================================*/

/* No container is open. */
static const size_t k_json_no_node = (size_t)-1;

/* The parser's reading position with the scan's own bookkeeping around it. Only the layout of objects and arrays is
   the scan's own: the parser recurses into them and builds a tree of allocations. */
typedef struct {
    json_parse_ctx in; /* in.nodes counts the nodes, in.depth the open containers */
    const char* text;
    const dsd_json_limits* limits;
    dsd_json_span_node* nodes;
    size_t cap;
    size_t open; /* innermost open container; while it is open, its own count holds the container around it */
    size_t name_start;
    size_t name_end;
    dsd_json_scan_code code;
} json_scan_ctx;

static int
json_scan_fail(json_scan_ctx* s, dsd_json_scan_code code, const char* what) {
    s->code = code;
    json_set_err(&s->in, what);
    return -1;
}

static size_t
json_scan_pos(const json_scan_ctx* s) {
    return (size_t)(s->in.p - s->text);
}

/* Make room for more nodes: twice as many as before, up to the limit. */
static int
json_scan_grow(json_scan_ctx* s) {
    const size_t limit = s->limits->nodes;
    if (s->cap >= limit) {
        return json_scan_fail(s, DSD_JSON_SCAN_LIMIT, "too many values");
    }
    size_t cap = (s->cap == 0U) ? 64U : limit;
    if (s->cap != 0U && s->cap < limit / 2U) {
        cap = s->cap * 2U;
    }
    if (cap > limit) {
        cap = limit;
    }
    dsd_json_span_node* nodes = NULL;
    if (cap <= (size_t)-1 / sizeof(*nodes)) {
        nodes = (dsd_json_span_node*)json_realloc(s->nodes, cap * sizeof(*nodes));
    }
    if (nodes == NULL) {
        return json_scan_fail(s, DSD_JSON_SCAN_MEMORY, "out of memory");
    }
    s->nodes = nodes;
    s->cap = cap;
    return 0;
}

/* Start a node at the reading position, under the name read last. */
static dsd_json_span_node*
json_scan_add(json_scan_ctx* s, dsd_json_type type) {
    if (s->in.nodes == s->cap && json_scan_grow(s) != 0) {
        return NULL;
    }
    dsd_json_span_node* node = &s->nodes[s->in.nodes++];
    node->type = type;
    node->start = json_scan_pos(s);
    node->end = node->start;
    node->name_start = s->name_start;
    node->name_end = s->name_end;
    node->nodes = 1U;
    s->name_start = 0U;
    s->name_end = 0U;
    return node;
}

/* Step over a string, from its opening quote. An escape that does not fit is left whole, for the error's place. */
static int
json_skip_string(json_parse_ctx* c) {
    c->p++;
    while (c->p < c->end) {
        const char* at = c->p;
        if (*at == '"') {
            c->p++;
            return 0;
        }
        if (*at == '\\') {
            unsigned int cp = 0U;
            c->p++;
            if (json_read_escape(c, &cp) != 0) {
                c->p = at;
                return -1;
            }
            continue;
        }
        const size_t seq = json_plain_char_len(c);
        if (seq == 0U) {
            return -1;
        }
        c->p += seq;
    }
    json_set_err(c, "unterminated string");
    return -1;
}

/* The type of the value that starts with @p ch. Returns 0, or -1 when none does. */
static int
json_type_from_first(char ch, dsd_json_type* type) {
    switch (ch) {
        case '{': *type = DSD_JSON_OBJECT; return 0;
        case '[': *type = DSD_JSON_ARRAY; return 0;
        case '"': *type = DSD_JSON_STRING; return 0;
        case 't':
        case 'f': *type = DSD_JSON_BOOL; return 0;
        case 'n': *type = DSD_JSON_NULL; return 0;
        default: *type = DSD_JSON_NUMBER; return (ch == '-' || json_is_digit(ch)) ? 0 : -1;
    }
}

static int
json_skip_scalar(json_parse_ctx* c, dsd_json_type type) {
    if (type == DSD_JSON_STRING) {
        return json_skip_string(c);
    }
    if (type == DSD_JSON_NUMBER) {
        return json_scan_number(c);
    }
    if (json_match_word(c, "true") || json_match_word(c, "false") || json_match_word(c, "null")) {
        return 0;
    }
    json_set_err(c, "unexpected character");
    return -1;
}

/* A member's name and the colon after it. */
static int
json_scan_name(json_scan_ctx* s) {
    json_parse_ctx* c = &s->in;
    json_skip_ws(c);
    if (!(c->p < c->end) || *c->p != '"') {
        json_set_err(c, "expected string");
        return -1;
    }
    s->name_start = json_scan_pos(s);
    if (json_skip_string(c) != 0) {
        return -1;
    }
    s->name_end = json_scan_pos(s);
    json_skip_ws(c);
    if (!(c->p < c->end) || *c->p != ':') {
        json_set_err(c, "expected ':'");
        return -1;
    }
    c->p++;
    return 0;
}

/* Open the container whose bracket is at the reading position. *due is cleared when nothing is in it. */
static int
json_scan_open(json_scan_ctx* s, dsd_json_type type, int* due) {
    json_parse_ctx* c = &s->in;
    if (c->depth >= s->limits->depth) {
        return json_scan_fail(s, DSD_JSON_SCAN_LIMIT, "nesting too deep");
    }
    dsd_json_span_node* node = json_scan_add(s, type);
    if (node == NULL) {
        return -1;
    }
    c->depth++;
    node->nodes = s->open;
    s->open = c->nodes - 1U;
    c->p++;
    json_skip_ws(c);
    if (c->p < c->end && *c->p == ((type == DSD_JSON_OBJECT) ? '}' : ']')) {
        *due = 0;
        return 0;
    }
    return (type == DSD_JSON_OBJECT) ? json_scan_name(s) : 0;
}

/* The value that is due at the reading position: a scalar whole, of a container its opening. */
static int
json_scan_value(json_scan_ctx* s, int* due) {
    json_parse_ctx* c = &s->in;
    if (!(c->p < c->end)) {
        json_set_err(c, "unexpected end of input");
        return -1;
    }
    dsd_json_type type = DSD_JSON_NULL;
    if (json_type_from_first(*c->p, &type) != 0) {
        json_set_err(c, "unexpected character");
        return -1;
    }
    if (type == DSD_JSON_OBJECT || type == DSD_JSON_ARRAY) {
        return json_scan_open(s, type, due);
    }
    dsd_json_span_node* node = json_scan_add(s, type);
    if (node == NULL || json_skip_scalar(c, type) != 0) {
        return -1;
    }
    node->end = json_scan_pos(s);
    *due = 0;
    return 0;
}

/* What follows a value inside the open container: a comma, after which another is due, or the closing bracket. */
static int
json_scan_after_value(json_scan_ctx* s, int* due) {
    json_parse_ctx* c = &s->in;
    dsd_json_span_node* node = &s->nodes[s->open];
    const int is_object = node->type == DSD_JSON_OBJECT;
    if (c->p < c->end && *c->p == ',') {
        c->p++;
        *due = 1;
        return is_object ? json_scan_name(s) : 0;
    }
    if (c->p < c->end && *c->p == (is_object ? '}' : ']')) {
        c->p++;
        c->depth--;
        const size_t around = node->nodes;
        node->end = json_scan_pos(s);
        node->nodes = c->nodes - s->open;
        s->open = around;
        return 0;
    }
    json_set_err(c, is_object ? "expected ',' or '}'" : "expected ',' or ']'");
    return -1;
}

/* The whole text: one value, white space around it and nothing else. */
static int
json_scan_document(json_scan_ctx* s) {
    json_parse_ctx* c = &s->in;
    int due = 1; /* a value must come next; otherwise one has just ended */
    if (c->end - c->p >= 3 && memcmp(c->p, "\xEF\xBB\xBF", 3U) == 0) {
        c->p += 3;
    }
    while (due || s->open != k_json_no_node) {
        json_skip_ws(c);
        if ((due ? json_scan_value(s, &due) : json_scan_after_value(s, &due)) != 0) {
            return -1;
        }
    }
    json_skip_ws(c);
    if (c->p != c->end) {
        json_set_err(c, "trailing content after JSON value");
        return -1;
    }
    return 0;
}

static int
json_scan_report(dsd_json_scan_error* err, dsd_json_scan_code code, size_t at, const char* what) {
    if (err != NULL) {
        err->code = code;
        err->at = at;
        err->what = what;
    }
    return (code == DSD_JSON_SCAN_OK) ? 0 : -1;
}

int
dsd_json_scan(const char* text, size_t len, const dsd_json_limits* limits, dsd_json_span_node** out,
              dsd_json_scan_error* err) {
    if (out != NULL) {
        *out = NULL;
    }
    if (text == NULL || limits == NULL || out == NULL) {
        return json_scan_report(err, DSD_JSON_SCAN_ARGUMENT, 0U, "missing argument");
    }
    /* Past PTRDIFF_MAX the distance between two places in the text has no value in C. */
    const size_t most = limits->bytes < (size_t)PTRDIFF_MAX ? limits->bytes : (size_t)PTRDIFF_MAX;
    if (len > most) {
        return json_scan_report(err, DSD_JSON_SCAN_LIMIT, most, "text too long");
    }
    json_scan_ctx s;
    DSD_MEMSET(&s, 0, sizeof(s));
    s.in.p = text;
    s.in.end = text + len;
    s.text = text;
    s.limits = limits;
    s.open = k_json_no_node;
    s.code = DSD_JSON_SCAN_GRAMMAR; /* what the functions shared with the parser report */
    if (json_scan_document(&s) != 0) {
        free(s.nodes);
        return json_scan_report(err, s.code, json_scan_pos(&s), s.in.err);
    }
    *out = s.nodes;
    return json_scan_report(err, DSD_JSON_SCAN_OK, len, "");
}

void
dsd_json_scan_free(dsd_json_span_node* root) {
    free(root);
}

const dsd_json_span_node*
dsd_json_span_first(const dsd_json_span_node* node) {
    return (node->nodes > 1U) ? node + 1 : NULL;
}

const dsd_json_span_node*
dsd_json_span_next(const dsd_json_span_node* parent, const dsd_json_span_node* child) {
    const dsd_json_span_node* next = child + child->nodes;
    return (next < parent + parent->nodes) ? next : NULL;
}

int
dsd_json_span_name_is(const char* text, const dsd_json_span_node* member, const char* name, size_t len) {
    if (member->name_end == 0U) {
        return 0;
    }
    json_parse_ctx c;
    DSD_MEMSET(&c, 0, sizeof(c));
    c.p = text + member->name_start + 1U; /* between the quotes */
    c.end = text + member->name_end - 1U;
    size_t seen = 0U;
    while (c.p < c.end) {
        char utf8[4] = {*c.p, 0, 0, 0};
        size_t n = 1U;
        if (*c.p++ == '\\') {
            unsigned int cp = 0U;
            if (json_read_escape(&c, &cp) != 0) {
                return 0;
            }
            n = json_utf8_encode(cp, utf8);
        }
        if (len - seen < n || memcmp(name + seen, utf8, n) != 0) {
            return 0;
        }
        seen += n;
    }
    return seen == len;
}

const dsd_json_span_node*
dsd_json_span_member(const char* text, const dsd_json_span_node* obj, const char* name, size_t len) {
    const dsd_json_span_node* last = NULL;
    if (obj->type != DSD_JSON_OBJECT) {
        return NULL;
    }
    for (const dsd_json_span_node* m = dsd_json_span_first(obj); m != NULL; m = dsd_json_span_next(obj, m)) {
        if (dsd_json_span_name_is(text, m, name, len)) {
            last = m;
        }
    }
    return last;
}
