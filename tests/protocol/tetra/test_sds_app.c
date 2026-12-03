// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * TETRA SDS user data (EN 300 392-2 clauses 14.7.1.10 and 29): the protocol identifier and its extension, the SDS-TL
 * message types, the type-3 elements of D-SDS-DATA, every text coding scheme, location system coding, messages with a
 * user data header (and their concatenation), the notice each message leaves in the event history, and the text bound.
 */

#include <assert.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/protocol/tetra/tetra.h>
#include <dsd-neo/protocol/tetra/tetra_mac.h>
#include <dsd-neo/protocol/tetra/tetra_mle.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tetra_calls.h"
#include "tetra_confirm.h"
#include "tetra_mle_pdu.h"
#include "tetra_sds_charsets.h"
#include "tetra_test_log.h"
#include "tetra_test_pdu.h"

#define SRC_SSI 1u
#define DST_SSI 2u

/* ---- Building PDUs ---------------------------------------------------------------------------------------------- */

/* A one-bit-per-byte buffer written MSB first. */
typedef struct {
    uint8_t b[8192];
    int n;
} bitbuf;

/* Write @p width bits of @p value, MSB first; past 32 bits, the leading ones are zero. */
static void
put(bitbuf* w, uint32_t value, int width) {
    for (int i = width - 1; i >= 0; i--) {
        w->b[w->n++] = (uint8_t)(i < 32 ? (value >> i) & 1u : 0u);
    }
}

static void
put_buf(bitbuf* w, const bitbuf* src) {
    DSD_MEMCPY(w->b + w->n, src->b, (size_t)src->n);
    w->n += src->n;
}

static void
put_octets(bitbuf* w, const char* octets, size_t count) {
    for (size_t i = 0; i < count; i++) {
        put(w, (uint8_t)octets[i], 8);
    }
}

static void
put_str(bitbuf* w, const char* text) {
    put_octets(w, text, strlen(text));
}

static void
reset(bitbuf* w) {
    DSD_MEMSET(w, 0, sizeof *w);
}

/* A D-SDS-DATA (table 14.13) from SSI @p calling with user defined data-4 @p ud and, when @p type3 is not NULL, the
 * type-3 elements in it (each with its M-bit), after the O-bit; MLE header first. */
static void
sds_pdu(bitbuf* out, uint32_t calling, const bitbuf* ud, const bitbuf* type3) {
    reset(out);
    put(out, TETRA_MLE_PD_CMCE, 3);
    put(out, TETRA_CMCE_D_SDS_DATA, 5);
    put(out, 1, 2);
    put(out, calling, 24);
    put(out, 3, 2);
    put(out, (uint32_t)ud->n, 11);
    put_buf(out, ud);
    if (type3) {
        put(out, 1, 1); /* O-bit */
        put_buf(out, type3);
        put(out, 0, 1); /* the last M-bit */
    } else {
        put(out, 0, 1); /* O-bit */
    }
}

/* One type-3 element (Annex E.1.1): M-bit, identifier, length; the caller writes @p length bits of content. */
static void
type3_head(bitbuf* w, uint32_t id, uint32_t length) {
    put(w, 1, 1);
    put(w, id, 4);
    put(w, length, 11);
}

/* An SDS-TRANSFER header (table 29.14) under @p pid without storage/forward control. */
static void
tl_transfer(bitbuf* ud, uint32_t pid, uint32_t reference) {
    put(ud, pid, 8);
    put(ud, TETRA_SDS_TL_TRANSFER, 4);
    put(ud, 0, 3); /* delivery report request, service selection */
    put(ud, 0, 1); /* storage/forward control */
    put(ud, reference, 8);
}

/* A message with a user data header (table 29.45) after its SDS-TRANSFER header: no time stamp, coding scheme
 * @p coding, the header @p udh (its length octet included) and the text @p text. */
static void
udh_message(bitbuf* ud, uint32_t reference, uint32_t coding, const char* udh, size_t udh_size, const char* text,
            size_t text_size) {
    reset(ud);
    tl_transfer(ud, 138, reference);
    put(ud, 0, 1);
    put(ud, coding, 7);
    put_octets(ud, udh, udh_size);
    put_octets(ud, text, text_size);
}

/* ---- Decoding --------------------------------------------------------------------------------------------------- */

static int
decode(const bitbuf* pdu, tetra_sds_pdu* out) {
    return tetra_sds_decode(pdu->b, pdu->n, out);
}

/* user defined data-4 @p ud from SRC_SSI, decoded. */
static int
decode_ud(const bitbuf* ud, tetra_sds_pdu* out) {
    static bitbuf pdu;
    sds_pdu(&pdu, SRC_SSI, ud, NULL);
    return decode(&pdu, out);
}

/* ---- Dispatching ------------------------------------------------------------------------------------------------ */

typedef struct {
    dsd_state* state;
    dsd_opts* opts;
    char log[8192];
} session;

/* A decoder state with an event history and a carrier a CRC-passed block proved, so notices reach the history. */
static session*
session_open(void) {
    session* s = (session*)calloc(1, sizeof(session));
    assert(s != NULL);
    s->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    s->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(s->state != NULL && s->opts != NULL);
    s->state->event_history_s = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    assert(s->state->event_history_s != NULL);
    init_event_history(&s->state->event_history_s[0], 0, 255);
    init_event_history(&s->state->event_history_s[1], 0, 255);
    tetra_confirm_note_signalling(s->state);
    return s;
}

static void
session_close(session* s) {
    dsd_state_ext_free_all(s->state);
    free(s->state->event_history_s);
    free(s->state);
    free(s->opts);
    free(s);
}

static uint64_t
notices(const session* s) {
    return s->state->event_history_s[0].push_seq;
}

/* The last notice. */
static const Event_History*
last(const session* s) {
    return &s->state->event_history_s[0].Event_History_Items[1];
}

/* user defined data-4 @p ud from @p calling, as the MAC delivers it to SSI @p dst. */
static void
send_from(session* s, uint32_t calling, uint32_t dst, const bitbuf* ud, const bitbuf* type3) {
    static bitbuf pdu;
    sds_pdu(&pdu, calling, ud, type3);
    tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, dst, s->opts, s->state, s->log, sizeof s->log);
}

static void
send_sds(session* s, const bitbuf* ud) {
    send_from(s, SRC_SSI, DST_SSI, ud, NULL);
}

/* The last notice's event text holds @p want. */
static int
notice_has(const session* s, const char* want) {
    const int ok = strstr(last(s)->event_string, want) != NULL;
    if (!ok) {
        DSD_FPRINTF(stderr, "  want: %s\n  got:  %s\n", want, last(s)->event_string);
    }
    return ok;
}

/* ---- The protocol identifier and the SDS-TL header -------------------------------------------------------------- */

/* Table 29.21 note 7: 127 and 255 escape to a 16-bit PID; 255's SDS-TL header follows the second octet. The low
 * octet equal to a known PID changes nothing: the extended PID is not that one. A missing second octet is
 * malformed. */
static int
test_pid_extension(void) {
    bitbuf ud;
    tetra_sds_pdu pdu;
    reset(&ud);
    put(&ud, 127, 8);
    put(&ud, 2, 8);
    put_str(&ud, "AB");
    int ok = decode_ud(&ud, &pdu) && pdu.data.pid == 0x7F02 && pdu.data.pid_extended
             && pdu.data.tl.message_type == TETRA_SDS_TL_NONE && pdu.data.app.content == TETRA_SDS_CONTENT_NONE;
    reset(&ud);
    put(&ud, 255, 8);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_REPORT, 4);
    put(&ud, 0, 4);
    put(&ud, 0x02, 8); /* consumed by destination */
    put(&ud, 9, 8);
    ok = ok && decode_ud(&ud, &pdu) && pdu.data.pid == 0xFF82 && pdu.data.pid_extended
         && pdu.data.tl.message_type == TETRA_SDS_TL_REPORT && pdu.data.tl.status == 0x02 && pdu.data.tl.reference == 9;
    reset(&ud);
    put(&ud, 127, 8);
    ok = ok && !decode_ud(&ud, &pdu);
    return ok;
}

/* Clause 14.8.52: user defined data-4 carries a PID, so fewer than 8 bits are malformed. */
static int
test_type4_shorter_than_pid(void) {
    bitbuf ud;
    tetra_sds_pdu pdu;
    reset(&ud);
    int ok = !decode_ud(&ud, &pdu);
    put(&ud, 0, 7);
    ok = ok && !decode_ud(&ud, &pdu);
    return ok;
}

/* Table 29.20: SDS-REPORT (with optional user data) and SDS-ACK under every SDS-TL PID, PID 140 included; an ACK
 * ends at its reference; types 3 to 15 keep their type and read no reference. */
static int
test_tl_message_types(void) {
    bitbuf ud;
    tetra_sds_pdu pdu;
    int ok = 1;
    const uint32_t pids[] = {130, 131, 138, 140, 200};
    for (size_t i = 0; i < sizeof pids / sizeof pids[0]; i++) {
        reset(&ud);
        put(&ud, pids[i], 8);
        put(&ud, TETRA_SDS_TL_REPORT, 4);
        put(&ud, 0, 4);
        put(&ud, 0x06, 8);
        put(&ud, 17, 8);
        put_str(&ud, "X");
        ok = ok && decode_ud(&ud, &pdu) && pdu.data.tl.message_type == TETRA_SDS_TL_REPORT && pdu.data.tl.status == 6
             && pdu.data.tl.reference == 17 && pdu.data.payload_bits == 8 && !pdu.data.concat_present;
        reset(&ud);
        put(&ud, pids[i], 8);
        put(&ud, TETRA_SDS_TL_ACK, 4);
        put(&ud, 0, 4);
        put(&ud, 0x00, 8);
        put(&ud, 18, 8);
        ok = ok && decode_ud(&ud, &pdu) && pdu.data.tl.message_type == TETRA_SDS_TL_ACK && pdu.data.tl.reference == 18;
        put(&ud, 0, 8);
        ok = ok && !decode_ud(&ud, &pdu);
    }
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, 9, 4);
    put(&ud, 0xABC, 12);
    ok = ok && decode_ud(&ud, &pdu) && pdu.data.tl.message_type == 9 && !pdu.data.tl.reference_valid
         && pdu.data.tl.reference == 0;
    return ok;
}

/* User defined data-2 and -3 (32 and 64 bits) carry no PID. */
static int
test_fixed_user_data(void) {
    bitbuf pdu;
    tetra_sds_pdu out;
    int ok = 1;
    for (uint32_t sdti = 1; sdti <= 2; sdti++) {
        reset(&pdu);
        put(&pdu, TETRA_MLE_PD_CMCE, 3);
        put(&pdu, TETRA_CMCE_D_SDS_DATA, 5);
        put(&pdu, 1, 2);
        put(&pdu, SRC_SSI, 24);
        put(&pdu, sdti, 2);
        put(&pdu, 0, sdti == 1 ? 32 : 64);
        put(&pdu, 0, 1);
        ok = ok && decode(&pdu, &out) && out.data.sdti == sdti && out.data.data_bits == (sdti == 1 ? 32 : 64)
             && !out.data.pid_present;
    }
    return ok;
}

/* ---- Type-3 elements -------------------------------------------------------------------------------------------- */

/* Table 14.86: the external subscriber number (its digits: length / 4, no count octet) and the DM-MS address (EN 300
 * 396-5 table B.19: type bit, SSI, extension for a TSI); others skipped; a bad length is malformed. */
static int
test_type3_elements(void) {
    bitbuf ud, t3, pdu;
    tetra_sds_pdu out;
    reset(&ud);
    put(&ud, 200, 8);
    put(&ud, TETRA_SDS_TL_TRANSFER, 4);
    put(&ud, 0, 12);
    reset(&t3);
    type3_head(&t3, 2, 12);
    put(&t3, 1, 4);
    put(&t3, 11, 4); /* '#' */
    put(&t3, 12, 4); /* '+' */
    type3_head(&t3, 4, 3);
    put(&t3, 5, 3);
    type3_head(&t3, 6, 49);
    put(&t3, 1, 1);
    put(&t3, 0x00ABCD, 24);
    put(&t3, 0x123456, 24);
    sds_pdu(&pdu, SRC_SSI, &ud, &t3);
    int ok = decode(&pdu, &out) && out.data.addr.external_valid && strcmp(out.data.addr.external, "1#+") == 0
             && out.data.addr.dmms_valid && out.data.addr.dmms_tsi && out.data.addr.dmms_ssi == 0x00ABCD
             && out.data.addr.dmms_extension == 0x123456;
    /* 24 digits; a DM-MS SSI of 25 bits. */
    reset(&t3);
    type3_head(&t3, 2, 96);
    for (int i = 0; i < 24; i++) {
        put(&t3, (uint32_t)(i % 10), 4);
    }
    type3_head(&t3, 6, 25);
    put(&t3, 0, 1);
    put(&t3, 77, 24);
    sds_pdu(&pdu, SRC_SSI, &ud, &t3);
    ok = ok && decode(&pdu, &out) && strcmp(out.data.addr.external, "012345678901234567890123") == 0
         && out.data.addr.dmms_valid && !out.data.addr.dmms_tsi && out.data.addr.dmms_ssi == 77;
    /* A number of 13 bits, 25 digits, a reserved digit, a DM-MS TSI of 25 bits. */
    const uint32_t bad[][2] = {{2, 13}, {2, 100}, {2, 4}, {6, 25}};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        reset(&t3);
        type3_head(&t3, bad[i][0], bad[i][1]);
        put(&t3, i == 2 ? 13u : 1u, i == 3 ? 1 : 4);
        put(&t3, 0, (int)bad[i][1] - (i == 3 ? 1 : 4));
        sds_pdu(&pdu, SRC_SSI, &ud, &t3);
        ok = ok && !decode(&pdu, &out);
    }
    return ok;
}

/* ---- Text coding schemes ---------------------------------------------------------------------------------------- */

/* Text under PID 2 in coding scheme @p coding: @p octets, decoded. */
static int
decode_text(uint32_t coding, const char* octets, size_t count, tetra_sds_pdu* out) {
    bitbuf ud;
    reset(&ud);
    put(&ud, 2, 8);
    put(&ud, coding, 8);
    put_octets(&ud, octets, count);
    return decode_ud(&ud, out);
}

/* Table 29.29 schemes 2 to 25 and 27: two characters of each, against the published mappings (Unicode's mapping
 * tables, RFC 1456 for VISCII); a byte the alphabet leaves undefined shows U+FFFD; a real C1 control becomes a space;
 * a PC code page's graphic in 0x80..0x9F and a VISCII letter in the C0 range stay letters. */
static int
test_eight_bit_schemes(void) {
    static const struct {
        uint8_t coding;
        char octets[3];
        const char* utf8;
    } k_cases[] = {
        {2, "\xA1\xFE", "\xC4\x84\xC5\xA3"},          /* ISO 8859-2: U+0104 U+0163 */
        {3, "\xA1\xA5", "\xC4\xA6\xEF\xBF\xBD"},      /* ISO 8859-3: U+0126, 0xA5 undefined */
        {4, "\xA2\xF2", "\xC4\xB8\xC5\x8D"},          /* ISO 8859-4: U+0138 U+014D */
        {5, "\xB0\xEF", "\xD0\x90\xD1\x8F"},          /* ISO 8859-5: U+0410 U+044F */
        {6, "\xC7\xA1", "\xD8\xA7\xEF\xBF\xBD"},      /* ISO 8859-6: U+0627, 0xA1 undefined */
        {7, "\xC1\xAE", "\xCE\x91\xEF\xBF\xBD"},      /* ISO 8859-7: U+0391, 0xAE undefined */
        {8, "\xE0\xFA", "\xD7\x90\xD7\xAA"},          /* ISO 8859-8: U+05D0 U+05EA */
        {9, "\xD0\xFE", "\xC4\x9E\xC5\x9F"},          /* ISO 8859-9: U+011E U+015F */
        {10, "\xA1\xFF", "\xC4\x84\xC4\xB8"},         /* ISO 8859-10: U+0104 U+0138 */
        {11, "\xA1\xFF", "\xE2\x80\x9D\xE2\x80\x99"}, /* ISO 8859-13: U+201D U+2019 */
        {12, "\xA1\xFF", "\xE1\xB8\x82\xC3\xBF"},     /* ISO 8859-14: U+1E02 U+00FF */
        {13, "\xA4\xBD", "\xE2\x82\xAC\xC5\x93"},     /* ISO 8859-15: U+20AC U+0153 */
        {14, "\x80\x9B", "\xC3\x87\xC2\xA2"},         /* CP437: U+00C7 U+00A2 */
        {15, "\x80\xEA", "\xCE\x91\xCE\x86"},         /* CP737: U+0391 U+0386 */
        {16, "\x9B\xD5", "\xC3\xB8\xC4\xB1"},         /* CP850: U+00F8 U+0131 */
        {17, "\x80\xFC", "\xC3\x87\xC5\x98"},         /* CP852: U+00C7 U+0158 */
        {18, "\x80\xEF", "\xD1\x92\xE2\x84\x96"},     /* CP855: U+0452 U+2116 */
        {19, "\x8D\xD5", "\xC4\xB1\xEF\xBF\xBD"},     /* CP857: U+0131, 0xD5 undefined */
        {20, "\x84\x9E", "\xC3\xA3\xE2\x82\xA7"},     /* CP860: U+00E3 U+20A7 */
        {21, "\x8B\x9E", "\xC3\x90\xE2\x82\xA7"},     /* CP861: U+00D0 U+20A7 */
        {22, "\x84\x98", "\xC3\x82\xC2\xA4"},         /* CP863: U+00C2 U+00A4 */
        {23, "\x9B\xAF", "\xC3\xB8\xC2\xA4"},         /* CP865: U+00F8 U+00A4 */
        {24, "\x80\xF0", "\xD0\x90\xD0\x81"},         /* CP866: U+0410 U+0401 */
        {25, "\x86\xFC", "\xCE\x86\xCE\xB0"},         /* CP869: U+0386 U+03B0 */
        {27, "\x02\x80", "\xE1\xBA\xB2\xE1\xBA\xA0"}, /* VISCII: U+1EB2 (in C0) U+1EA0 */
        {
            27,
            "\x14\x41",
            "\xE1\xBB\xB6"
            "A",
        },                     /* VISCII: U+1EF6, ASCII */
        {2, "\x85\x41", " A"}, /* ISO 8859-2: the C1 control NEL is a space */
    };

    int ok = 1;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        tetra_sds_pdu pdu;
        const int good = decode_text(k_cases[i].coding, k_cases[i].octets, 2, &pdu)
                         && pdu.data.app.content == TETRA_SDS_CONTENT_TEXT
                         && strcmp(pdu.data.app.text.text, k_cases[i].utf8) == 0;
        if (!good) {
            DSD_FPRINTF(stderr, "  scheme %u case %zu: got \"%s\"\n", (unsigned)k_cases[i].coding, i,
                        pdu.data.app.text.text);
        }
        ok = ok && good;
    }
    /* Not a whole number of octets: malformed. */
    bitbuf ud;
    reset(&ud);
    put(&ud, 2, 8);
    put(&ud, 5, 8);
    put(&ud, 0x41, 7);
    tetra_sds_pdu pdu;
    ok = ok && !decode_ud(&ud, &pdu);
    return ok;
}

/* Schemes 28 to 31 (reserved), 32 to 126 (user defined) and 127 (extension) are named, not decoded. */
static int
test_undecoded_schemes(void) {
    int ok = 1;
    const uint8_t schemes[] = {28, 31, 32, 126, 127};
    for (size_t i = 0; i < sizeof schemes; i++) {
        tetra_sds_pdu pdu;
        ok = ok && decode_text(schemes[i], "AB", 2, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_TEXT_CODING
             && pdu.data.app.coding == schemes[i] && pdu.data.app.text.len == 0;
    }
    return ok;
}

/* Clause 29.5.4.2 note 1: seven characters in seven octets end in seven zero bits, which read as an eighth '@'; the
 * same bits can be a real '@', so the decoder keeps it. */
static int
test_gsm7_seven_characters(void) {
    /* "ABCDEFG" packed LSB first (TS 123 038 6.1.2.1.1). */
    static const char k_packed[7] = {'\x41', '\xE1', '\x90', '\x58', '\x34', '\x1E', '\x01'};
    bitbuf ud;
    reset(&ud);
    put(&ud, 2, 8);
    put(&ud, 0, 8);
    put_octets(&ud, k_packed, sizeof k_packed);
    tetra_sds_pdu pdu;
    return decode_ud(&ud, &pdu) && strcmp(pdu.data.app.text.text, "ABCDEFG@") == 0;
}

/* ---- Location system -------------------------------------------------------------------------------------------- */

/* PIDs 3 and 131 (clauses 29.5.5 to 29.5.7) carry a location system coding scheme (table 29.44); a missing one is
 * malformed. */
static int
test_location_system(void) {
    int ok = 1;
    const uint32_t codings[] = {0, 1, 2, 127, 128, 254, 255};
    for (size_t i = 0; i < sizeof codings / sizeof codings[0]; i++) {
        bitbuf ud;
        tetra_sds_pdu pdu;
        reset(&ud);
        put(&ud, 3, 8);
        put(&ud, codings[i], 8);
        put_str(&ud, "$GP");
        ok = ok && decode_ud(&ud, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_LOCATION
             && pdu.data.app.coding == codings[i];
        reset(&ud);
        tl_transfer(&ud, 131, 5);
        put(&ud, codings[i], 8);
        ok = ok && decode_ud(&ud, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_LOCATION
             && pdu.data.app.coding == codings[i];
    }
    /* The notice names each coding by table 29.44, at the edges of its ranges. */
    static const char* const k_names[] = {
        "NMEA 0183;",          "RTCM SC-104;",        "2 (reserved);",   "127 (reserved);",
        "128 (user defined);", "254 (user defined);", "255 (reserved);",
    };
    session* s = session_open();
    for (size_t i = 0; i < sizeof codings / sizeof codings[0]; i++) {
        bitbuf ud;
        reset(&ud);
        tl_transfer(&ud, 131, 5);
        put(&ud, codings[i], 8);
        send_sds(s, &ud);
        char want[64];
        DSD_SNPRINTF(want, sizeof want, "PID: 131 (location system); TL: TRANSFER; REF: 5; CODING: %s", k_names[i]);
        ok = ok && notice_has(s, want);
    }
    session_close(s);
    bitbuf ud;
    tetra_sds_pdu pdu;
    reset(&ud);
    put(&ud, 3, 8);
    ok = ok && !decode_ud(&ud, &pdu);
    reset(&ud);
    tl_transfer(&ud, 131, 5);
    ok = ok && !decode_ud(&ud, &pdu);
    return ok;
}

/* ---- User data header ------------------------------------------------------------------------------------------- */

static int
decode_udh(uint32_t coding, const char* udh, size_t udh_size, const char* text, size_t text_size, tetra_sds_pdu* out) {
    bitbuf ud;
    udh_message(&ud, 7, coding, udh, udh_size, text, text_size);
    return decode_ud(&ud, out);
}

/* A single message: no concatenation element, 1 of 1, or an element TS 123 040 9.2.3.24.1 says to ignore (total 0,
 * sequence 0, sequence above the total) is text at once; a concatenation element of the wrong length is ignored. */
static int
test_udh_single(void) {
    static const struct {
        char udh[8];
        size_t size;
    } k_single[] = {
        {"\x00", 1},
        {"\x05\x00\x03\x11\x01\x01", 6},
        {"\x05\x00\x03\x11\x00\x01", 6},
        {"\x05\x00\x03\x11\x02\x00", 6},
        {"\x05\x00\x03\x11\x02\x03", 6},
        {"\x06\x00\x04\x11\x02\x01\x00", 7},
        {"\x06\x08\x04\x12\x34\x01\x01", 7},
    };

    int ok = 1;
    for (size_t i = 0; i < sizeof k_single / sizeof k_single[0]; i++) {
        tetra_sds_pdu pdu;
        const int good = decode_udh(1, k_single[i].udh, k_single[i].size, "Hi", 2, &pdu)
                         && pdu.data.app.content == TETRA_SDS_CONTENT_TEXT && strcmp(pdu.data.app.text.text, "Hi") == 0
                         && pdu.data.app.udh_octets == k_single[i].size;
        if (!good) {
            DSD_FPRINTF(stderr, "  single UDH case %zu: content %u\n", i, (unsigned)pdu.data.app.content);
        }
        ok = ok && good;
    }
    return ok;
}

/* A header holding any element besides the concatenation ones is named by the first such element, in either order,
 * unless it also makes the message a part (test_udh_concat_other_element()); one whose elements overrun it or leave an
 * octet over is malformed; one longer than the SDU leaves the text with no start, so the PDU is malformed. */
static int
test_udh_named(void) {
    tetra_sds_pdu pdu;
    int ok = decode_udh(1, "\x04\x05\x02\x0B\x84", 5, "Hi", 2, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_IE
             && pdu.data.app.udh_ie == 5;
    ok = ok && decode_udh(1, "\x09\x00\x03\x11\x01\x01\x05\x02\x0B\x84", 10, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_IE && pdu.data.app.udh_ie == 5;
    ok = ok && decode_udh(1, "\x09\x05\x02\x0B\x84\x00\x03\x11\x01\x01", 10, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_IE && pdu.data.app.udh_ie == 5;
    for (int first = 0; first < 2; first++) {
        const char* udh =
            first ? "\x09\x05\x02\x0B\x84\x00\x03\x11\x02\x01" : "\x09\x00\x03\x11\x02\x01\x05\x02\x0B\x84";
        ok = ok && decode_udh(1, udh, 10, "Hi", 2, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART
             && pdu.data.app.udh_reference == 0x11 && pdu.data.app.udh_total == 2 && pdu.data.app.udh_sequence == 1;
    }
    ok = ok && decode_udh(1, "\x06\x00\x03\x11\x02\x01\x00", 7, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_MALFORMED;
    ok = ok && decode_udh(1, "\x05\x00\x04\x11\x02\x01", 6, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_MALFORMED;
    ok = ok && !decode_udh(1, "\x09\x00\x03", 3, "", 0, &pdu);
    return ok;
}

/* A multipart element makes the message a part: its 16-bit reference reads most significant octet first; sequence
 * 255 of 255 is a part like any other; an element to ignore after a valid one leaves the valid one in force. */
static int
test_udh_part(void) {
    tetra_sds_pdu pdu;
    int ok = decode_udh(1, "\x06\x08\x04\x12\x34\x02\x01", 7, "Hi", 2, &pdu)
             && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && pdu.data.app.udh_wide
             && pdu.data.app.udh_reference == 0x1234 && pdu.data.app.udh_total == 2 && pdu.data.app.udh_sequence == 1;
    ok = ok && decode_udh(1, "\x05\x00\x03\x99\xFF\xFF", 6, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && !pdu.data.app.udh_wide
         && pdu.data.app.udh_reference == 0x99 && pdu.data.app.udh_sequence == 255;
    /* An element that must be ignored (sequence 0; clause 29.5.11.9) replaces no valid one before it. */
    ok = ok && decode_udh(1, "\x0A\x00\x03\x11\x02\x01\x00\x03\x22\x00\x01", 11, "HALF", 4, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && pdu.data.app.udh_reference == 0x11
         && pdu.data.app.udh_total == 2 && pdu.data.app.udh_sequence == 1;
    ok = ok && decode_udh(1, "\x0A\x00\x03\x11\x02\x01\x00\x03\x22\x00\x00", 11, "HALF", 4, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && pdu.data.app.udh_reference == 0x11;
    /* The last of duplicated valid concatenation elements counts. */
    ok = ok && decode_udh(1, "\x0A\x00\x03\x11\x02\x01\x00\x03\x22\x03\x02", 11, "Hi", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && pdu.data.app.udh_reference == 0x22
         && pdu.data.app.udh_total == 3 && pdu.data.app.udh_sequence == 2;
    return ok;
}

/* GSM 7-bit text after a header: decoded when the header with its length octet is a whole number of septets (7
 * octets), where the fill-bit reading of TS 123 040 and a text from the next octet agree; named otherwise. */
static int
test_udh_seven_bit(void) {
    /* "Hi" packed: 0x48 0x69 -> C8 34. */
    tetra_sds_pdu pdu;
    int ok = decode_udh(0, "\x06\x08\x04\x12\x34\x01\x01", 7, "\xC8\x34", 2, &pdu)
             && pdu.data.app.content == TETRA_SDS_CONTENT_TEXT && strcmp(pdu.data.app.text.text, "Hi") == 0;
    ok = ok && decode_udh(0, "\x05\x00\x03\x11\x01\x01", 6, "\xC8\x34", 2, &pdu)
         && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_7BIT && pdu.data.app.udh_octets == 6;
    return ok;
}

/* ---- Notices ---------------------------------------------------------------------------------------------------- */

/* What a message that is not text says, in the notice and in the summary line. */
static int
test_notice_forms(void) {
    session* s = session_open();
    bitbuf ud;
    udh_message(&ud, 17, 1, "\x04\x05\x02\x0B\x84", 5, "Hi", 2);
    send_sds(s, &ud);
    int ok = notice_has(s, "SDS SRC: 1; TGT: 2; PID: 138 (message with user data header); TL: TRANSFER; REF: 17; "
                           "UDH IE: 5 (not decoded); DATA: 64 bits;")
             && strstr(s->log, "[TETRA CMCE D-SDS-DATA] CC=1 src_SSI=1 CPTI=1 SDTI=3 data_bits=88 PID=138 TL=TRANSFER "
                               "ref=17\n")
                    != NULL;
    reset(&ud);
    tl_transfer(&ud, 136, 3);
    put(&ud, 0xDEADBEEF, 32);
    send_sds(s, &ud);
    ok = ok
         && notice_has(s, "SDS SRC: 1; TGT: 2; PID: 136 (end-to-end encrypted); TL: TRANSFER; REF: 3; DATA: 32 bits;");
    reset(&ud);
    tl_transfer(&ud, 130, 4);
    put(&ud, 31, 8);
    put_str(&ud, "AB");
    send_sds(s, &ud);
    ok = ok
         && notice_has(s, "PID: 130 (text messaging); TL: TRANSFER; REF: 4; TEXT CODING: 31 (reserved, not decoded); "
                          "DATA: 24 bits;");
    reset(&ud);
    tl_transfer(&ud, 130, 4);
    put(&ud, 1, 8);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "SDS SRC: 1; TGT: 2; PID: 130 (text messaging); TL: TRANSFER; REF: 4; TEXT: (empty);");
    reset(&ud);
    tl_transfer(&ud, 192, 9);
    put(&ud, 0, 24);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 192 (user defined, registered to Teltronic); TL: TRANSFER; REF: 9; DATA: 24 bits;");
    reset(&ud);
    tl_transfer(&ud, 0xC8, 9);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 200 (user defined, registered to Sepura ltd);");
    reset(&ud);
    put(&ud, 0x54, 8);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 84 (user defined); DATA: 0 bits;");
    reset(&ud);
    put(&ud, 0, 8);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 0 (reserved); DATA: 0 bits;");
    reset(&ud);
    put(&ud, 127, 8);
    put(&ud, 2, 8);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 0x7F02 (extended); DATA: 0 bits;") && strstr(s->log, " PID=0x7F02\n") != NULL;
    reset(&ud);
    tl_transfer(&ud, 131, 5);
    put(&ud, 0, 8);
    put_str(&ud, "$GPGGA");
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 131 (location system); TL: TRANSFER; REF: 5; CODING: NMEA 0183; DATA: 56 bits;");
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, 9, 4);
    put(&ud, 0, 4);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 130 (text messaging); TL: TYPE 9 (application defined); DATA: 4 bits;")
         && strstr(s->log, " TL=TYPE 9 (application defined)\n") != NULL;
    session_close(s);
    return ok;
}

/* An SDS-REPORT or SDS-ACK names its delivery status (table 29.16) and reference, under PID 140 too. */
static int
test_notice_reports(void) {
    session* s = session_open();

    static const struct {
        uint8_t status;
        const char* name;
    } k_status[] = {
        {0x00, "0x00 (receipt acknowledged by destination)"},
        {0x02, "0x02 (consumed by destination)"},
        {0x06, "0x06 (concatenation-part receipt acknowledged by destination)"},
        {0x23, "0x23 (temporary error, reserved value)"},
        {0x90, "0x90 (user application defined)"},
        {0xA0, "0xA0 (reserved)"},
    };

    int ok = 1;
    bitbuf ud;
    for (size_t i = 0; i < sizeof k_status / sizeof k_status[0]; i++) {
        reset(&ud);
        put(&ud, 140, 8);
        put(&ud, TETRA_SDS_TL_REPORT, 4);
        put(&ud, 0, 4);
        put(&ud, k_status[i].status, 8);
        put(&ud, 17, 8);
        send_sds(s, &ud);
        char want[160];
        DSD_SNPRINTF(want, sizeof want, "PID: 140 (concatenated SDS); TL: REPORT; REF: 17; STATUS: %s;",
                     k_status[i].name);
        ok = ok && notice_has(s, want) && strstr(last(s)->event_string, "DATA") == NULL;
    }
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_ACK, 4);
    put(&ud, 0, 4);
    put(&ud, 0x02, 8);
    put(&ud, 33, 8);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "PID: 130 (text messaging); TL: ACK; REF: 33; STATUS: 0x02 (consumed by destination);");
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_REPORT, 4);
    put(&ud, 0, 4);
    put(&ud, 0x00, 8);
    put(&ud, 34, 8);
    put_str(&ud, "X");
    send_sds(s, &ud);
    ok = ok && notice_has(s, "TL: REPORT; REF: 34; STATUS: 0x00 (receipt acknowledged by destination); DATA: 8 bits;");
    session_close(s);
    return ok;
}

/* The forward address (clause 29.3.1) is the original source of an SDS-TRANSFER and the original destination of an
 * SDS-REPORT; a service centre (type 0) is named as one; type 7 is no address. A text keeps its notice and gains the
 * original source. */
static int
test_notice_forward_address(void) {
    session* s = session_open();
    bitbuf ud;
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_TRANSFER, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 8, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_SSI, 3);
    put(&ud, 4242, 24);
    put(&ud, 1, 8);
    put_str(&ud, "OK");
    send_sds(s, &ud);
    int ok = notice_has(s, "SDS SRC: 1; TGT: 2; ORIG SRC: 4242;") && strcmp(last(s)->text_message, "OK") == 0
             && strstr(last(s)->event_string, "PID") == NULL;
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_REPORT, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 0x00, 8);
    put(&ud, 8, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_TSI, 3);
    put(&ud, 4242, 24);
    put(&ud, 0x123456, 24);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "STATUS: 0x00 (receipt acknowledged by destination); ORIG DST: 4242 (MNI 0x123456);");
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_REPORT, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 0x02, 8);
    put(&ud, 8, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_SNA, 3);
    put(&ud, 5, 8);
    send_sds(s, &ud);
    /* Short number addressing is defined only from an MS to the SwMI (table 29.18 note 1): no original party. */
    ok = ok && notice_has(s, "STATUS: 0x02 (consumed by destination); FWD ADDR: SNA 5;")
         && strstr(last(s)->event_string, "ORIG") == NULL;
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_TRANSFER, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 8, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_NONE, 3);
    put(&ud, 1, 8);
    put_str(&ud, "OK");
    send_sds(s, &ud);
    ok = ok && strcmp(last(s)->text_message, "OK") == 0 && strstr(last(s)->event_string, "ORIG") == NULL;
    /* An external subscriber number is another address space than an SSI of the same digits (table 29.18). */
    reset(&ud);
    put(&ud, 130, 8);
    put(&ud, TETRA_SDS_TL_TRANSFER, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 8, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_EXTERNAL, 3);
    put(&ud, 4, 8);
    put(&ud, 0x4242, 16);
    put(&ud, 1, 8);
    put_str(&ud, "OK");
    send_sds(s, &ud);
    ok = ok && notice_has(s, "SDS SRC: 1; TGT: 2; ORIG SRC: EXT 4242;");
    session_close(s);
    return ok;
}

/* The longest notice: maximal SSIs, a 24-digit external number, a DM-MS TSI, the longest registered assignee of
 * an SDS-TL PID, the longest delivery status name and a 24-digit original destination, whole in the event text. */
static int
test_notice_worst_case(void) {
    session* s = session_open();
    bitbuf ud, t3;
    reset(&ud);
    put(&ud, 0xCC, 8);
    put(&ud, TETRA_SDS_TL_REPORT, 4);
    put(&ud, 0, 3);
    put(&ud, 1, 1);
    put(&ud, 0x5D, 8);
    put(&ud, 255, 8);
    put(&ud, 0, 5);
    put(&ud, TETRA_SDS_FORWARD_EXTERNAL, 3);
    put(&ud, 24, 8);
    for (int i = 0; i < 24; i++) {
        put(&ud, 9, 4);
    }
    put(&ud, 0, 1024);
    reset(&t3);
    type3_head(&t3, 2, 96);
    for (int i = 0; i < 24; i++) {
        put(&t3, 8, 4);
    }
    type3_head(&t3, 6, 49);
    put(&t3, 1, 1);
    put(&t3, 0xFFFFFF, 24);
    put(&t3, 0xFFFFFF, 24);
    send_from(s, 0xFFFFFF, 0xFFFFFF, &ud, &t3);
    const char* want =
        "SDS SRC: 16777215; EXT: 888888888888888888888888; TGT: 16777215; DM-MS: 16777215 (MNI 0xFFFFFF); "
        "PID: 204 "
        "(user defined, registered to Federal Agency for Public Safety Radio (BDBOS)); TL: REPORT; REF: "
        "255; STATUS: 0x5D (concatenation entity has not received some of the concatenation parts, "
        "message discarded); ORIG DST: EXT 999999999999999999999999; DATA: 1024 bits;";
    const int ok = notice_has(s, want);
    session_close(s);
    return ok;
}

/* User defined data-2 and -3 are named by their form. */
static int
test_notice_fixed_user_data(void) {
    session* s = session_open();
    bitbuf pdu;
    reset(&pdu);
    put(&pdu, TETRA_MLE_PD_CMCE, 3);
    put(&pdu, TETRA_CMCE_D_SDS_DATA, 5);
    put(&pdu, 1, 2);
    put(&pdu, SRC_SSI, 24);
    put(&pdu, 1, 2);
    put(&pdu, 0, 32);
    put(&pdu, 0, 1);
    tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, DST_SSI, s->opts, s->state, s->log, sizeof s->log);
    const int ok = notice_has(s, "SDS SRC: 1; TGT: 2; USER DATA-2: 32 bits;");
    session_close(s);
    return ok;
}

/* An SDS-SHORT REPORT in a D-STATUS (table 29.13) is named by its type (table 29.23) and reference. */
static int
test_notice_short_report(void) {
    session* s = session_open();
    static const char* const k_names[4] = {
        "protocol or encoding not supported",
        "destination memory full",
        "message received",
        "message consumed",
    };
    int ok = 1;
    for (uint32_t type = 0; type < 4; type++) {
        bitbuf pdu;
        reset(&pdu);
        put(&pdu, TETRA_MLE_PD_CMCE, 3);
        put(&pdu, TETRA_CMCE_D_STATUS, 5);
        put(&pdu, 1, 2);
        put(&pdu, SRC_SSI, 24);
        put(&pdu, 0x7C00u | (type << 8) | 0xE5u, 16);
        put(&pdu, 0, 1);
        tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, DST_SSI, s->opts, s->state, s->log, sizeof s->log);
        char want[128];
        DSD_SNPRINTF(want, sizeof want, "STATUS SRC: 1; TGT: 2; STATUS: 0x%04X; SHORT REPORT: %s; REF: 229;",
                     (unsigned)(0x7C00u | (type << 8) | 0xE5u), k_names[type]);
        ok = ok && notice_has(s, want);
    }
    session_close(s);
    return ok;
}

/* ---- Messages in parts ------------------------------------------------------------------------------------------ */

/* Part @p sequence of @p total of a message concatenated by a user data header with 8-bit reference @p reference (or
 * 16-bit when @p wide): Latin-1 text unless @p coding says otherwise. */
static void
udh_part(bitbuf* ud, int wide, uint32_t reference, uint8_t total, uint8_t sequence, uint32_t coding, const char* text,
         size_t text_size) {
    char udh[8];
    size_t n = 0;
    if (wide) {
        const char h[7] = {6, 8, 4, (char)(reference >> 8), (char)reference, (char)total, (char)sequence};
        DSD_MEMCPY(udh, h, sizeof h);
        n = sizeof h;
    } else {
        const char h[6] = {5, 0, 3, (char)reference, (char)total, (char)sequence};
        DSD_MEMCPY(udh, h, sizeof h);
        n = sizeof h;
    }
    udh_message(ud, sequence, coding, udh, n, text, text_size);
}

/* Parts arrive out of order and repeated: the message completes once, with the text of its parts in order, and only
 * then leaves a notice. */
static int
test_udh_concat_text(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x42, 3, 2, 1, "LO W", 4);
    send_sds(s, &ud);
    int ok = strstr(s->log, "[TETRA SDS CONCAT] CC=1 src_SSI=1 PID=138 UDH=8-bit ref=66 part=2/3 received=1\n") != NULL
             && notices(s) == before;
    send_sds(s, &ud);
    ok = ok && strstr(s->log, "part=2/3 received=1 duplicate") != NULL;
    udh_part(&ud, 0, 0x42, 3, 3, 1, "ORLD", 4);
    send_sds(s, &ud);
    udh_part(&ud, 0, 0x42, 3, 1, 1, "HEL", 3);
    send_sds(s, &ud);
    ok = ok && strstr(s->log, "PID=138 UDH=8-bit ref=66 part=1/3 received=3 complete\n") != NULL
         && notices(s) == before + 1 && strcmp(last(s)->text_message, "HELLO WORLD") == 0
         && notice_has(s, "SDS SRC: 1; TGT: 2;");
    /* A 16-bit reference, and segments in two coding schemes. */
    udh_part(&ud, 1, 0x1234, 2, 2, 26, "\x00\xE9", 2);
    send_sds(s, &ud);
    udh_part(&ud, 1, 0x1234, 2, 1, 1, "Caf", 3);
    send_sds(s, &ud);
    ok = ok && strstr(s->log, "UDH=16-bit ref=4660 part=1/2 received=2 complete") != NULL
         && strcmp(last(s)->text_message, "Caf\xC3\xA9") == 0;
    session_close(s);
    return ok;
}

/* A segment that cannot be shown names the whole message, with no partial text: a coding scheme with no decoder, or
 * 7-bit text after a header that is not a whole number of septets. */
static int
test_udh_concat_named(void) {
    session* s = session_open();
    bitbuf ud;
    udh_part(&ud, 0, 7, 3, 1, 1, "AB", 2);
    send_sds(s, &ud);
    udh_part(&ud, 0, 7, 3, 2, 31, "CD", 2);
    send_sds(s, &ud);
    udh_part(&ud, 0, 7, 3, 3, 1, "EF", 2);
    send_sds(s, &ud);
    int ok = notice_has(
                 s, "PID: 138 (message with user data header); TL: TRANSFER; CONCAT REF: 7; TEXT CODING: 31 (reserved, "
                    "not decoded); DATA: 216 bits;")
             && last(s)->text_message[0] == '\0';
    udh_part(&ud, 0, 8, 2, 1, 0, "\xC8\x34", 2);
    send_sds(s, &ud);
    udh_part(&ud, 0, 8, 2, 2, 1, "EF", 2);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "TEXT CODING: 7-bit after a 6-octet UDH (not decoded);")
         && last(s)->text_message[0] == '\0';
    session_close(s);
    return ok;
}

/* Each scheme numbers its messages on its own: a PID 140 message, an 8-bit and a 16-bit header message with the same
 * number, sender and recipient each complete from their own parts. */
static int
test_concat_schemes_apart(void) {
    session* s = session_open();
    bitbuf ud;
    udh_part(&ud, 0, 5, 2, 1, 1, "A8", 2);
    send_sds(s, &ud);
    udh_part(&ud, 1, 5, 2, 1, 1, "A16", 3);
    send_sds(s, &ud);
    reset(&ud);
    tl_transfer(&ud, 140, 1);
    put(&ud, 0, 3);
    put(&ud, 0, 1);
    put(&ud, 5, 4);
    put(&ud, 2, 8);
    put(&ud, 1, 8);
    put(&ud, 2, 8); /* payload PID: simple text */
    put(&ud, 1, 8);
    put_str(&ud, "A140");
    send_sds(s, &ud);
    udh_part(&ud, 1, 5, 2, 2, 1, "B16", 3);
    send_sds(s, &ud);
    int ok = strcmp(last(s)->text_message, "A16B16") == 0;
    udh_part(&ud, 0, 5, 2, 2, 1, "B8", 2);
    send_sds(s, &ud);
    ok = ok && strcmp(last(s)->text_message, "A8B8") == 0;
    reset(&ud);
    tl_transfer(&ud, 140, 2);
    put(&ud, 0, 3);
    put(&ud, 0, 1);
    put(&ud, 5, 4);
    put(&ud, 2, 8);
    put(&ud, 2, 8);
    put_str(&ud, "B140");
    send_sds(s, &ud);
    ok = ok && strcmp(last(s)->text_message, "A140B140") == 0;
    session_close(s);
    return ok;
}

/* The head of part @p sequence of 2 of a PID 140 message with concatenation reference @p reference, stored and
 * forwarded for original source SSI @p origin (table 29.14 with a forward address, table 29.60); the caller appends
 * the rest of the part. */
static void
fwd140_head(bitbuf* ud, uint32_t reference, uint8_t sequence, uint32_t origin) {
    reset(ud);
    put(ud, 140, 8);
    put(ud, TETRA_SDS_TL_TRANSFER, 4);
    put(ud, 0, 3);
    put(ud, 1, 1);        /* storage/forward control */
    put(ud, sequence, 8); /* SDS-TL message reference */
    put(ud, 0, 5);        /* validity period */
    put(ud, TETRA_SDS_FORWARD_SSI, 3);
    put(ud, origin, 24);
    put(ud, 0, 4); /* concatenation control: no extension */
    put(ud, reference, 4);
    put(ud, 2, 8);
    put(ud, sequence, 8);
}

/* Parts with the same sender, recipient and reference but another original source (the forward address of a
 * storing/forwarding entity, clause 29.3.1), another DM-MS destination or another external number (two subscribers
 * behind one gateway) are two messages, and each completes with its own parts; one originator reaching the target
 * through two relays is split too (the safe side). */
static int
test_concat_route_in_key(void) {
    session* s = session_open();
    bitbuf ud, t3;
    const uint64_t before = notices(s);
    for (uint32_t origin = 10; origin <= 11; origin++) {
        reset(&ud);
        put(&ud, 140, 8);
        put(&ud, TETRA_SDS_TL_TRANSFER, 4);
        put(&ud, 0, 3);
        put(&ud, 1, 1);
        put(&ud, 1, 8);
        put(&ud, 0, 5);
        put(&ud, TETRA_SDS_FORWARD_SSI, 3);
        put(&ud, origin, 24);
        put(&ud, 0, 4);
        put(&ud, 6, 4);
        put(&ud, 2, 8);
        put(&ud, origin == 10 ? 1 : 2, 8);
        if (origin == 10) {
            put(&ud, 2, 8);
            put(&ud, 1, 8);
        }
        put_str(&ud, "X");
        send_sds(s, &ud);
    }
    int ok = notices(s) == before && strstr(s->log, "received=1\n") != NULL;
    for (uint32_t dmms = 20; dmms <= 21; dmms++) {
        udh_part(&ud, 0, 9, 2, (uint8_t)(dmms - 19), 1, "Y", 1);
        reset(&t3);
        type3_head(&t3, 6, 25);
        put(&t3, 0, 1);
        put(&t3, dmms, 24);
        send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    }
    ok = ok && notices(s) == before && strstr(s->log, "received=1\n") != NULL;
    tetra_mle_forget_reassembly(s->state); /* four messages held: the next would evict one */
    for (uint32_t digit = 2; digit <= 3; digit++) {
        udh_part(&ud, 0, 0x70, 2, (uint8_t)(digit - 1), 1, "E", 1);
        reset(&t3);
        type3_head(&t3, 2, 8);
        put(&t3, 1, 4);
        put(&t3, digit, 4);
        send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    }
    ok = ok && notices(s) == before && strstr(s->log, "received=1\n") != NULL;
    udh_part(&ud, 0, 0x70, 2, 2, 1, "F", 1);
    reset(&t3);
    type3_head(&t3, 2, 8);
    put(&t3, 1, 4);
    put(&t3, 2, 4);
    send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    ok = ok && notices(s) == before + 1 && strcmp(last(s)->text_message, "EF") == 0
         && notice_has(s, "SDS SRC: 1; EXT: 12; TGT: 2;");
    for (uint32_t relay = 3; relay <= 4; relay++) {
        fwd140_head(&ud, 7, (uint8_t)(relay - 2), 4242);
        if (relay == 3) {
            put(&ud, 2, 8);
            put(&ud, 1, 8);
        }
        put_str(&ud, "R");
        send_from(s, relay, DST_SSI, &ud, NULL);
    }
    ok = ok && notices(s) == before + 1 && strstr(s->log, "received=1\n") != NULL;
    session_close(s);
    return ok;
}

/* Parts that name no addressed party (an event label alone) are not assembled, whatever they carry: two such messages
 * cannot be told apart. A single message with a user data header (1 of 1) needs no assembly and is shown. */
static int
test_concat_unresolved_recipient(void) {
    session* s = session_open();
    bitbuf ud, pdu;
    const uint64_t before = notices(s);
    int ok = 0;
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        reset(&ud);
        put(&ud, 12, 8);
        put(&ud, 0, 4);
        put(&ud, 3, 4);
        put(&ud, 2, 8);
        put(&ud, sequence, 8);
        if (sequence == 1) {
            put(&ud, 200, 8);
        }
        put(&ud, 0xA5, 8);
        sds_pdu(&pdu, SRC_SSI, &ud, NULL);
        tetra_test_mle_logged(pdu.b, pdu.n, 1, s->opts, s->state, s->log, sizeof s->log);
        if (sequence == 1) {
            ok = strstr(s->log, "PID=12 payload_PID=200 ref=3 part=1/2 recipient unknown; not assembled\n") != NULL;
        }
    }
    ok = ok && strstr(s->log, "PID=12 ref=3 part=2/2 recipient unknown; not assembled\n") != NULL
         && notices(s) == before;
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        udh_part(&ud, 0, 4, 2, sequence, 1, "Z", 1);
        sds_pdu(&pdu, SRC_SSI, &ud, NULL);
        tetra_test_mle_logged(pdu.b, pdu.n, 1, s->opts, s->state, s->log, sizeof s->log);
    }
    ok = ok && strstr(s->log, "UDH=8-bit ref=4 part=2/2 recipient unknown; not assembled\n") != NULL
         && notices(s) == before;
    udh_message(&ud, 1, 1, "\x05\x00\x03\x04\x01\x01", 6, "Solo", 4);
    sds_pdu(&pdu, SRC_SSI, &ud, NULL);
    tetra_test_mle_logged(pdu.b, pdu.n, 1, s->opts, s->state, s->log, sizeof s->log);
    ok = ok && notices(s) == before + 1 && strcmp(last(s)->text_message, "Solo") == 0;
    session_close(s);
    return ok;
}

/* A PID 140 message whose part 1 arrives last is decoded under the payload PID part 1 names: location system data and
 * a vendor PID are named with it, and a user data header inside that asks for concatenation is named, never
 * assembled again. The notice gives the concatenation reference, not the SDS-TL reference of the part that arrived
 * last (each part has its own). */
static int
test_concat_payload_pids(void) {
    static const struct {
        uint8_t pid;
        const char* first;
        size_t first_size;
        const char* want;
    } k_cases[] = {
        {
            131,
            "\x00$GP",
            4,
            "PID: 140 (concatenated SDS); PAYLOAD PID: 131 (location system); TL: TRANSFER; CONCAT REF: 1; "
            "CODING: NMEA 0183; DATA: 40 bits;",
        },
        {
            200,
            "\x01\x02",
            2,
            "PAYLOAD PID: 200 (user defined, registered to Sepura ltd); TL: TRANSFER; CONCAT REF: 2; DATA: "
            "24 bits;",
        },
        {
            138,
            "\x01\x05\x00\x03\x07\x02\x01",
            7,
            "PAYLOAD PID: 138 (message with user data header); TL: TRANSFER; CONCAT REF: 3; UDH concatenation "
            "inside "
            "concatenated SDS (not decoded); DATA: 64 bits;",
        },
    };

    session* s = session_open();
    int ok = 1;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        bitbuf ud;
        for (int sequence = 2; sequence >= 1; sequence--) {
            reset(&ud);
            tl_transfer(&ud, 140, (uint32_t)(40 + sequence));
            put(&ud, 0, 3);
            put(&ud, 0, 1);
            put(&ud, (uint32_t)(i + 1), 4);
            put(&ud, 2, 8);
            put(&ud, (uint32_t)sequence, 8);
            if (sequence == 1) {
                put(&ud, k_cases[i].pid, 8);
                put_octets(&ud, k_cases[i].first, k_cases[i].first_size);
            } else {
                put(&ud, 0x41, 8);
            }
            send_sds(s, &ud);
        }
        ok = ok && notice_has(s, k_cases[i].want) && last(s)->text_message[0] == '\0'
             && strstr(last(s)->event_string, "; REF:") == NULL;
    }
    session_close(s);
    return ok;
}

/* A message's parts all come from one reception: a retune between them starts it over. */
static int
test_udh_concat_reception_changed(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x31, 2, 1, 1, "AB", 2);
    send_sds(s, &ud);
    dsd_trunk_tuning_generation_advance();
    udh_part(&ud, 0, 0x31, 2, 2, 1, "CD", 2);
    send_sds(s, &ud);
    const int ok = notices(s) == before && strstr(s->log, "part=2/2 received=1\n") != NULL;
    session_close(s);
    return ok;
}

/* Without a carrier a CRC-passed block proved, a complete message leaves no notice. */
static int
test_udh_concat_unproven_carrier(void) {
    session* s = session_open();
    dsd_state_ext_free_all(s->state);
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x32, 2, 1, 1, "AB", 2);
    send_sds(s, &ud);
    udh_part(&ud, 0, 0x32, 2, 2, 1, "CD", 2);
    send_sds(s, &ud);
    const char* staged = dsd_event_staged_text(s->state, 0);
    const int ok = strstr(s->log, "complete") != NULL && notices(s) == before && (staged == NULL || staged[0] == '\0');
    session_close(s);
    return ok;
}

/* Part @p sequence of @p total of a PID 12 message with reference @p reference, written in its extended form (an
 * extension octet) when @p extended; part 1 names PID 2 (simple text, Latin-1). */
static void
pid12_part(bitbuf* ud, uint32_t reference, int extended, uint8_t total, uint8_t sequence, const char* text) {
    reset(ud);
    put(ud, 12, 8);
    put(ud, 0, 3);
    put(ud, extended ? 1u : 0u, 1);
    if (extended) {
        put(ud, reference >> 4, 8);
    }
    put(ud, reference & 15u, 4);
    put(ud, total, 8);
    put(ud, sequence, 8);
    if (sequence == 1) {
        put(ud, 2, 8);
        put(ud, 1, 8);
    }
    put_str(ud, text);
}

/* Table 29.60: references 0 to 15 written with and without the extension octet are one reference. Parts in order: the
 * progress line of part 2 names the payload PID part 1 gave. */
static int
test_concat_reference_encodings(void) {
    session* s = session_open();
    bitbuf ud;
    pid12_part(&ud, 5, 0, 2, 1, "Sh");
    send_sds(s, &ud);
    pid12_part(&ud, 5, 1, 2, 2, "ort");
    send_sds(s, &ud);
    const int ok = strstr(s->log, "PID=12 payload_PID=2 ref=5 part=2/2 received=2 complete") != NULL
                   && strcmp(last(s)->text_message, "Short") == 0;
    session_close(s);
    return ok;
}

/* A part that counts another total than the parts held discards the message; the next part starts a new one. */
static int
test_concat_changed_total(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x51, 2, 1, 1, "A", 1);
    send_sds(s, &ud);
    udh_part(&ud, 0, 0x51, 3, 1, 1, "A", 1);
    send_sds(s, &ud);
    int ok = strstr(s->log, "SDS CONCAT") == NULL;
    udh_part(&ud, 0, 0x51, 2, 2, 1, "B", 1);
    send_sds(s, &ud);
    ok = ok && strstr(s->log, "ref=81 part=2/2 received=1\n") != NULL && notices(s) == before;
    session_close(s);
    return ok;
}

/* Four messages are collected at once; a fifth takes the place of the one idle longest. */
static int
test_concat_eviction(void) {
    session* s = session_open();
    bitbuf ud;
    for (uint32_t reference = 1; reference <= 5; reference++) {
        dsd_decode_clock_test_set_ns(2000000000ULL + reference * 1000000000ULL);
        pid12_part(&ud, reference, 0, 2, 1, "P");
        send_sds(s, &ud);
    }
    pid12_part(&ud, 1, 0, 2, 2, "1");
    send_sds(s, &ud);
    int ok = strstr(s->log, "ref=1 part=2/2 received=1\n") != NULL;
    pid12_part(&ud, 5, 0, 2, 2, "5");
    send_sds(s, &ud);
    ok = ok && strcmp(last(s)->text_message, "P5") == 0;
    session_close(s);
    dsd_decode_clock_test_set_ns(1000000000ULL);
    return ok;
}

/* ---- The text bound --------------------------------------------------------------------------------------------- */

/* Send a five-part message (UDH 8-bit reference @p reference) of @p count Latin-1 octets of @p octet followed by
 * @p tail (or nothing). */
static void
send_long_text(session* s, uint32_t reference, size_t count, char octet, const char* tail) {
    static char text[1100];
    DSD_MEMSET(text, octet, count);
    const size_t tail_size = tail ? strlen(tail) : 0;
    DSD_MEMCPY(text + count, tail, tail_size);
    const size_t total = count + tail_size;
    const size_t per_part = (total + 4) / 5;
    for (uint8_t sequence = 1; sequence <= 5; sequence++) {
        const size_t start = (size_t)(sequence - 1) * per_part;
        size_t size = 0;
        if (start < total) {
            size = total - start < per_part ? total - start : per_part;
        }
        bitbuf ud;
        udh_part(&ud, 0, reference, 5, sequence, 1, text + start, size);
        send_sds(s, &ud);
    }
}

/* Assembled text keeps up to 1999 bytes (the event history's text field), ending between characters: exactly 1999
 * bytes are kept whole and committed; a two-byte character across the bound ends the text before it. */
static int
test_text_bound(void) {
    session* s = session_open();
    send_long_text(s, 1, 999, '\xE9', "A");
    int ok = strlen(last(s)->text_message) == 1999
             && strncmp(last(s)->text_message + 1996,
                        "\xC3\xA9"
                        "A",
                        3)
                    == 0;
    send_long_text(s, 2, 1000, '\xE9', NULL);
    ok = ok && strlen(last(s)->text_message) == 1998 && strcmp(last(s)->text_message + 1996, "\xC3\xA9") == 0;
    session_close(s);
    return ok;
}

/* ---- Addressing, conflicts and bounds --------------------------------------------------------------------------- */

/* A type-3 element that occurs again: the same address is accepted; another address, or an element no address fits
 * (EN 300 396-5 table B.19), makes the PDU malformed: the message's party would be unknown. */
static int
test_type3_repeated(void) {
    bitbuf ud, t3, pdu;
    tetra_sds_pdu out;
    reset(&ud);
    put(&ud, 200, 8);
    put(&ud, TETRA_SDS_TL_TRANSFER, 4);
    put(&ud, 0, 12);
    int ok = 1;
    for (uint32_t c = 0; c < 6; c++) {
        reset(&t3);
        if (c < 3) {
            type3_head(&t3, 2, 8);
            put(&t3, 1, 4);
            put(&t3, 2, 4);
            type3_head(&t3, 2, 8);
            put(&t3, 1, 4);
            static const uint32_t k_second[3] = {2, 3, 13}; /* the same, another, a reserved digit */
            put(&t3, k_second[c], 4);
        } else {
            type3_head(&t3, 6, 25);
            put(&t3, 0, 1);
            put(&t3, 77, 24);
            if (c == 3) {
                type3_head(&t3, 6, 25);
                put(&t3, 0, 1);
                put(&t3, 77, 24);
            } else if (c == 4) {
                type3_head(&t3, 6, 1);
                put(&t3, 0, 1);
            } else {
                type3_head(&t3, 6, 49);
                put(&t3, 1, 1);
                put(&t3, 77, 24);
                put(&t3, 0x123456, 24);
            }
        }
        sds_pdu(&pdu, SRC_SSI, &ud, &t3);
        const int want = c == 0 || c == 3;
        const int got = decode(&pdu, &out);
        if (got != want) {
            DSD_FPRINTF(stderr, "  repeated type-3 case %u: decoded %d\n", (unsigned)c, got);
        }
        ok = ok && got == want;
    }
    return ok;
}

/* D-STATUS after a reserved calling party type (table 14.43): the status is at an unknown place, so no SDS-SHORT
 * REPORT is claimed, in the summary or the notice; the notice says only that the type is reserved. Too short for a
 * status at all, it is malformed. */
static int
test_status_reserved_party(void) {
    session* s = session_open();
    bitbuf pdu;
    tetra_sds_pdu out;
    reset(&pdu);
    put(&pdu, TETRA_MLE_PD_CMCE, 3);
    put(&pdu, TETRA_CMCE_D_STATUS, 5);
    put(&pdu, 3, 2);
    put(&pdu, 0x7EE5, 16);
    put(&pdu, 0, 1);
    int ok = decode(&pdu, &out) && out.status.calling.reserved_type && !out.status.short_report;
    tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, DST_SSI, s->opts, s->state, s->log, sizeof s->log);
    ok = ok && notice_has(s, "STATUS SRC: 0; TGT: 2; CALLING PARTY TYPE: 3 (reserved, not decoded);")
         && strstr(last(s)->event_string, "SHORT REPORT") == NULL && strstr(s->log, "short_report") == NULL
         && strstr(s->log, "[TETRA CMCE D-STATUS] CC=1 CPTI=3(reserved; rest not read)\n") != NULL;
    pdu.n--;
    ok = ok && !decode(&pdu, &out);
    session_close(s);
    return ok;
}

/* The summary of a D-SDS-DATA after a reserved calling party type names the type alone: nothing after it was read. */
static int
test_data_reserved_party_summary(void) {
    session* s = session_open();
    bitbuf pdu;
    reset(&pdu);
    put(&pdu, TETRA_MLE_PD_CMCE, 3);
    put(&pdu, TETRA_CMCE_D_SDS_DATA, 5);
    put(&pdu, 0, 2);
    put(&pdu, 0, 19);
    tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, DST_SSI, s->opts, s->state, s->log, sizeof s->log);
    const int ok = strstr(s->log, "[TETRA CMCE D-SDS-DATA] CC=1 CPTI=0(reserved; rest not read)\n") != NULL
                   && strstr(s->log, "SDTI") == NULL && notice_has(s, "CALLING PARTY TYPE: 0 (reserved, not decoded);");
    session_close(s);
    return ok;
}

/* The text after a user data header fills whole characters, in a single message and in a part alike: 7-bit text after
 * an ambiguous header is still packed into octets, UCS-2 into 16-bit units. A part's text is decoded only once the
 * message is complete. */
static int
test_udh_text_width(void) {
    bitbuf ud;
    tetra_sds_pdu pdu;
    udh_message(&ud, 7, 0, "\x05\x00\x03\x11\x01\x01", 6, "\xC8", 1);
    put(&ud, 0, 1);
    int ok = !decode_ud(&ud, &pdu);
    udh_message(&ud, 7, 0, "\x05\x00\x03\x11\x02\x01", 6, "\xC8", 1);
    put(&ud, 0, 1);
    ok = ok && !decode_ud(&ud, &pdu);
    udh_message(&ud, 7, 26, "\x05\x00\x03\x11\x02\x01", 6, "\x00", 1);
    ok = ok && !decode_ud(&ud, &pdu);
    udh_message(&ud, 7, 26, "\x05\x00\x03\x11\x02\x01", 6, "\x00\x41", 2);
    ok = ok && decode_ud(&ud, &pdu) && pdu.data.app.content == TETRA_SDS_CONTENT_UDH_PART && pdu.data.app.text.len == 0;
    return ok;
}

/* A part whose header also holds another element is still a part: a different segment under a number already held
 * discards the message, whichever arrives first, so no text joins the two; a message with such an element in any of
 * its parts completes once and is named by it, with no text. */
static int
test_udh_concat_other_element(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    int ok = 1;
    for (int opaque_first = 0; opaque_first < 2; opaque_first++) {
        const uint8_t reference = (uint8_t)(0x60 + opaque_first);
        const char port[10] = {9, 0, 3, (char)reference, 2, 1, 5, 2, 0x0B, (char)0x84};
        for (int step = 0; step < 2; step++) {
            if ((step == 0) == (opaque_first == 1)) {
                udh_message(&ud, 1, 1, port, sizeof port, "NEW", 3);
            } else {
                udh_part(&ud, 0, reference, 2, 1, 1, "OLD", 3);
            }
            send_sds(s, &ud);
        }
        udh_part(&ud, 0, reference, 2, 2, 1, "tail", 4);
        send_sds(s, &ud);
        ok = ok && notices(s) == before && strstr(s->log, "part=2/2 received=1\n") != NULL;
    }
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        const char port[10] = {9, 0, 3, 0x62, 2, (char)sequence, 5, 2, 0x0B, (char)0x84};
        udh_message(&ud, sequence, 1, port, sizeof port, sequence == 1 ? "AB" : "CD", 2);
        send_sds(s, &ud);
        ok = ok && notices(s) == before + (sequence == 2 ? 1u : 0u);
    }
    ok = ok
         && notice_has(s, "SDS SRC: 1; TGT: 2; PID: 138 (message with user data header); TL: TRANSFER; CONCAT REF: 98; "
                          "UDH IE: 5 (not decoded); DATA: 208 bits;")
         && last(s)->text_message[0] == '\0';
    /* Another element in a later segment names the message, even after an earlier segment that cannot be shown. */
    udh_part(&ud, 0, 0x63, 2, 1, 0, "\xC8\x34", 2);
    send_sds(s, &ud);
    const char port[10] = {9, 0, 3, 0x63, 2, 2, 5, 2, 0x0B, (char)0x84};
    udh_message(&ud, 2, 1, port, sizeof port, "CD", 2);
    send_sds(s, &ud);
    ok = ok && notice_has(s, "CONCAT REF: 99; UDH IE: 5 (not decoded);");
    session_close(s);
    return ok;
}

/* A user data header inside a PID 12 message can reach 256 octets with its length octet (table 29.45: the length
 * octet counts the octets after it, up to 255); the notice gives that whole length. */
static int
test_udh_longest_header(void) {
    session* s = session_open();
    bitbuf body, ud;
    reset(&body);
    put(&body, 0, 1);
    put(&body, 0, 7); /* GSM 7-bit */
    put(&body, 255, 8);
    for (int i = 0; i < 51; i++) {
        put_octets(&body, "\x00\x03\x11\x01\x01", 5); /* 1 of 1: no concatenation */
    }
    put_octets(&body, "\xC8\x34", 2);
    const int split = 200 * 8;
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        reset(&ud);
        put(&ud, 12, 8);
        put(&ud, 0, 4);
        put(&ud, 9, 4);
        put(&ud, 2, 8);
        put(&ud, sequence, 8);
        if (sequence == 1) {
            put(&ud, 138, 8);
        }
        for (int i = sequence == 1 ? 0 : split; i < (sequence == 1 ? split : body.n); i++) {
            put(&ud, body.b[i], 1);
        }
        send_sds(s, &ud);
    }
    const int ok = notice_has(s, "PAYLOAD PID: 138 (message with user data header); CONCAT REF: 9; TEXT CODING: 7-bit "
                                 "after a 256-octet UDH (not decoded);");
    session_close(s);
    return ok;
}

/* A LIP message keeps the rest of its addressing in its notice: the external number and DM-MS address of a PID 10
 * message, and the original source of a forwarded PID 140 message that carries LIP. */
static int
test_lip_notice_addressing(void) {
    session* s = session_open();
    bitbuf ud, t3;
    reset(&ud);
    put(&ud, 10, 8);
    put(&ud, 1, 2); /* LIP PDU type: with an extension (table 6.91) */
    put(&ud, 3, 4); /* long location report (table 6.92) */
    put(&ud, 0, 18);
    reset(&t3);
    type3_head(&t3, 2, 8);
    put(&t3, 1, 4);
    put(&t3, 2, 4);
    type3_head(&t3, 6, 25);
    put(&t3, 0, 1);
    put(&t3, 20, 24);
    send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    int ok = notice_has(s, "SDS SRC: 1; EXT: 12; TGT: 2; DM-MS: 20; LIP: long location report (not decoded);");
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        fwd140_head(&ud, 6, sequence, 4242);
        if (sequence == 1) {
            put(&ud, 10, 8);
            put(&ud, 1, 2);
            put(&ud, 3, 4);
            put(&ud, 0, 2);
        } else {
            put(&ud, 0, 16);
        }
        send_sds(s, &ud);
    }
    ok = ok && notice_has(s, "SDS SRC: 1; TGT: 2; LIP: long location report (not decoded); ORIG SRC: 4242;");
    session_close(s);
    return ok;
}

/* The charset helper gives U+FFFD for every byte of a scheme it does not map, ASCII bytes included. */
static int
test_charset_unknown_scheme(void) {
    return tetra_sds_charset_scalar(31, 0x41) == 0xFFFDu && tetra_sds_charset_scalar(0, 0x41) == 0xFFFDu
           && tetra_sds_charset_scalar(26, 0x41) == 0xFFFDu && tetra_sds_charset_scalar(2, 0x41) == 0x41u
           && tetra_sds_charset_scalar(1, 0xE9) == 0xE9u;
}

/* A part whose LLC FCS fails never reaches the reassembly (the CRC/FEC gate): with the other part held, nothing
 * completes; the same part with a good FCS completes the message once. */
static int
test_udh_concat_bad_fcs(void) {
    session* s = session_open();
    bitbuf ud, pdu;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x55, 2, 2, 1, "ld", 2);
    send_sds(s, &ud);
    udh_part(&ud, 0, 0x55, 2, 1, 1, "Wor", 3);
    sds_pdu(&pdu, SRC_SSI, &ud, NULL);
    int ok = 1;
    for (int corrupt = 1; corrupt >= 0; corrupt--) {
        ttb_block b = {0};
        const int start = ttb_resource(&b, 0, TETRA_MAC_ADDR_SSI, DST_SSI);
        ttb_resource_flags(&b, 0);
        ttb_put(&b, 6, 4); /* LLC PDU type 0110: BL-UDATA with FCS */
        const int sdu = b.n;
        ttb_put_bits(&b, pdu.b, pdu.n);
        ttb_put(&b, tetra_llc_fcs32(b.bits + sdu, b.n - sdu) ^ (uint32_t)corrupt, 32);
        ttb_close_resource(&b, start);
        ttb_finish(&b, TTB_SCH_F_BITS, -1);
        tetra_mac_parse_schd(b.bits, b.n, 1, s->opts, s->state);
        const char* staged = dsd_event_staged_text(s->state, 0);
        ok = ok && notices(s) == before + (corrupt ? 0u : 1u) && (staged == NULL || staged[0] == '\0');
    }
    ok = ok && strcmp(last(s)->text_message, "World") == 0;
    session_close(s);
    return ok;
}

/* D-STATUS carries the type-3 addressing D-SDS-DATA does (table 14.14): shown in the notice, and a malformed address
 * (a DM-MS address no address fits, EN 300 396-5 table B.19) makes the PDU malformed before anything is published. */
static int
test_status_addressing(void) {
    session* s = session_open();
    bitbuf pdu;
    tetra_sds_pdu out;
    for (int good = 1; good >= 0; good--) {
        reset(&pdu);
        put(&pdu, TETRA_MLE_PD_CMCE, 3);
        put(&pdu, TETRA_CMCE_D_STATUS, 5);
        put(&pdu, 1, 2);
        put(&pdu, SRC_SSI, 24);
        put(&pdu, 0x7EE5, 16);
        put(&pdu, 1, 1); /* O-bit */
        type3_head(&pdu, 2, 8);
        put(&pdu, 1, 4);
        put(&pdu, 2, 4);
        type3_head(&pdu, 6, good ? 25u : 1u);
        put(&pdu, 0, 1);
        if (good) {
            put(&pdu, 20, 24);
        }
        put(&pdu, 0, 1); /* the last M-bit */
        const uint64_t before = notices(s);
        tetra_test_mle_to_ssi_logged(pdu.b, pdu.n, 1, DST_SSI, s->opts, s->state, s->log, sizeof s->log);
        if (good) {
            if (!decode(&pdu, &out) || !out.status.addr.dmms_valid || !out.status.addr.external_valid
                || !notice_has(s, "STATUS SRC: 1; EXT: 12; TGT: 2; DM-MS: 20; STATUS: 0x7EE5; SHORT REPORT: message "
                                  "received; REF: 229;")) {
                session_close(s);
                return 0;
            }
        } else if (decode(&pdu, &out) || notices(s) != before || strstr(s->log, "short_report") != NULL) {
            session_close(s);
            return 0;
        }
    }
    session_close(s);
    return 1;
}

/* A 16-bit payload PID through reassembly (table 29.21 note 7): part 1 arriving last names the whole message by it and
 * nothing is decoded as the PID its low octet happens to equal; part 1 with the escape octet alone is malformed. */
static int
test_concat_extended_payload_pid(void) {
    session* s = session_open();
    bitbuf ud;
    for (int sequence = 2; sequence >= 1; sequence--) {
        reset(&ud);
        put(&ud, 12, 8);
        put(&ud, 0, 4);
        put(&ud, 11, 4);
        put(&ud, 2, 8);
        put(&ud, (uint32_t)sequence, 8);
        if (sequence == 1) {
            put(&ud, 255, 8);
            put(&ud, 130, 8);
        }
        put_str(&ud, "AB");
        send_sds(s, &ud);
    }
    int ok = notice_has(s, "PID: 12 (concatenated SDS); PAYLOAD PID: 0xFF82 (extended); CONCAT REF: 11; DATA: 32 "
                           "bits;")
             && last(s)->text_message[0] == '\0';
    reset(&ud);
    put(&ud, 12, 8);
    put(&ud, 0, 4);
    put(&ud, 12, 4);
    put(&ud, 2, 8);
    put(&ud, 1, 8);
    put(&ud, 255, 8);
    tetra_sds_pdu out;
    ok = ok && !decode_ud(&ud, &out);
    session_close(s);
    return ok;
}

/* A segment of a message with a user data header may carry the table 29.45 time stamp: the header length follows it,
 * so the text is found either way; a segment whose time stamp runs past its end never enters the reassembly. */
static int
test_udh_concat_timestamp(void) {
    session* s = session_open();
    bitbuf ud;
    tetra_sds_pdu out;
    reset(&ud);
    tl_transfer(&ud, 138, 1);
    put(&ud, 1, 1); /* time stamp used */
    put(&ud, 1, 7);
    put(&ud, 0x12, 20); /* a time stamp cut short */
    int ok = !decode_ud(&ud, &out);
    const uint64_t before = notices(s);
    for (uint8_t sequence = 1; sequence <= 2; sequence++) {
        reset(&ud);
        tl_transfer(&ud, 138, sequence);
        put(&ud, sequence == 1 ? 1u : 0u, 1);
        put(&ud, 1, 7);
        if (sequence == 1) {
            put(&ud, 0x123456, 24); /* time stamp, table 29.40 */
        }
        put_octets(&ud, sequence == 1 ? "\x05\x00\x03\x64\x02\x01" : "\x05\x00\x03\x64\x02\x02", 6);
        put_str(&ud, sequence == 1 ? "Ti" : "me");
        send_sds(s, &ud);
    }
    ok = ok && notices(s) == before + 1 && strcmp(last(s)->text_message, "Time") == 0;
    session_close(s);
    return ok;
}

/* A scan's switch to another target (the carrier boundary and the visit reset, issue #890) starts every message over:
 * part 2 heard on the new visit, its carrier proven, neither stages text nor leaves a notice until the matching part 1
 * arrives on that visit too. */
static int
test_udh_concat_scan_switch(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 0x34, 2, 1, 1, "AB", 2);
    send_sds(s, &ud);
    tetra_forget_carrier(s->state);
    s->state->carrier_seq++;
    tetra_scan_visit_reset(s->opts, s->state);
    tetra_confirm_note_signalling(s->state);
    udh_part(&ud, 0, 0x34, 2, 2, 1, "CD", 2);
    send_sds(s, &ud);
    const char* staged = dsd_event_staged_text(s->state, 0);
    int ok = notices(s) == before && strstr(s->log, "part=2/2 received=1\n") != NULL
             && (staged == NULL || staged[0] == '\0');
    udh_part(&ud, 0, 0x34, 2, 1, 1, "ab", 2);
    send_sds(s, &ud);
    ok = ok && notices(s) == before + 1 && strcmp(last(s)->text_message, "abCD") == 0;
    session_close(s);
    return ok;
}

/* The same SSI in two networks is two addresses: DM-MS destinations and forwarded original sources that differ only
 * in their extension (MCC and MNC) are two messages, and each completes with its own part. */
static int
test_concat_route_extension_in_key(void) {
    session* s = session_open();
    bitbuf ud, t3;
    const uint64_t before = notices(s);
    for (uint32_t net = 1; net <= 2; net++) {
        udh_part(&ud, 0, 0x71, 2, (uint8_t)net, 1, "D", 1);
        reset(&t3);
        type3_head(&t3, 6, 49);
        put(&t3, 1, 1);
        put(&t3, 77, 24);
        put(&t3, net * 0x111111u, 24);
        send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    }
    int ok = notices(s) == before && strstr(s->log, "received=1\n") != NULL;
    udh_part(&ud, 0, 0x71, 2, 2, 1, "M", 1);
    reset(&t3);
    type3_head(&t3, 6, 49);
    put(&t3, 1, 1);
    put(&t3, 77, 24);
    put(&t3, 0x111111u, 24);
    send_from(s, SRC_SSI, DST_SSI, &ud, &t3);
    ok = ok && notices(s) == before + 1 && strcmp(last(s)->text_message, "DM") == 0
         && notice_has(s, "DM-MS: 77 (MNI 0x111111);");
    tetra_mle_forget_reassembly(s->state);
    for (uint8_t sequence = 1; sequence <= 3; sequence++) {
        const uint32_t net = sequence == 2 ? 0x222222u : 0x111111u;
        reset(&ud);
        put(&ud, 140, 8);
        put(&ud, TETRA_SDS_TL_TRANSFER, 4);
        put(&ud, 0, 3);
        put(&ud, 1, 1);
        put(&ud, sequence, 8);
        put(&ud, 0, 5);
        put(&ud, TETRA_SDS_FORWARD_TSI, 3);
        put(&ud, 4242, 24);
        put(&ud, net, 24);
        put(&ud, 0, 4);
        put(&ud, 8, 4);
        put(&ud, 2, 8);
        put(&ud, sequence == 1 ? 1u : 2u, 8);
        if (sequence == 1) {
            put(&ud, 2, 8);
            put(&ud, 1, 8);
        }
        put_str(&ud, sequence == 1 ? "F" : "w");
        send_sds(s, &ud);
        ok = ok && notices(s) == before + (sequence == 3 ? 2u : 1u);
    }
    ok = ok && strcmp(last(s)->text_message, "Fw") == 0;
    session_close(s);
    return ok;
}

/* A single message numbered 1 of 1 under a reference still collecting parts ends that message: the reference is in use
 * for a whole message, so a later part cannot join the parts held before it. Only that key's message ends: the same
 * reference to another recipient still completes. */
static int
test_udh_single_ends_pending(void) {
    session* s = session_open();
    bitbuf ud;
    const uint64_t before = notices(s);
    udh_part(&ud, 0, 99, 2, 1, 1, "OLD", 3);
    send_sds(s, &ud);
    udh_part(&ud, 0, 99, 2, 1, 1, "KEEP", 4);
    send_from(s, SRC_SSI, DST_SSI + 1u, &ud, NULL);
    udh_message(&ud, 2, 1, "\x05\x00\x03\x63\x01\x01", 6, "ALONE", 5);
    send_sds(s, &ud);
    int ok = notices(s) == before + 1 && strcmp(last(s)->text_message, "ALONE") == 0;
    udh_part(&ud, 0, 99, 2, 2, 1, "tail", 4);
    send_sds(s, &ud);
    ok = ok && notices(s) == before + 1 && strstr(s->log, "part=2/2 received=1\n") != NULL;
    udh_part(&ud, 0, 99, 2, 2, 1, "ME", 2);
    send_from(s, SRC_SSI, DST_SSI + 1u, &ud, NULL);
    ok = ok && notices(s) == before + 2 && strcmp(last(s)->text_message, "KEEPME") == 0;
    session_close(s);
    return ok;
}

/* A segment that cannot be shown names the message even after earlier segments filled the text: no prefix of the text
 * is published. */
static int
test_udh_concat_named_after_full(void) {
    session* s = session_open();
    bitbuf ud;
    char latin[240];
    DSD_MEMSET(latin, 0xE9, sizeof latin); /* e acute: two UTF-8 bytes each */
    for (uint8_t sequence = 1; sequence <= 6; sequence++) {
        if (sequence < 6) {
            udh_part(&ud, 0, 0x77, 6, sequence, 1, latin, sizeof latin);
        } else {
            udh_part(&ud, 0, 0x77, 6, sequence, 31, "XY", 2);
        }
        send_sds(s, &ud);
    }
    const int ok = strstr(s->log, "part=6/6 received=6 complete") != NULL
                   && notice_has(s, "TEXT CODING: 31 (reserved, not decoded);") && last(s)->text_message[0] == '\0';
    session_close(s);
    return ok;
}

/* The most parts a message can have, 255, the last of them first: one row, its text in sequence order. */
static int
test_udh_concat_255_parts(void) {
    session* s = session_open();
    bitbuf ud;
    char want[256];
    const uint64_t before = notices(s);
    for (unsigned i = 0; i < 255u; i++) {
        want[i] = (char)('A' + (i % 26u));
    }
    want[255] = '\0';
    int ok = 1;
    for (unsigned n = 0; n < 255u; n++) {
        const uint8_t sequence = (uint8_t)(n == 0 ? 255u : n);
        udh_part(&ud, 0, 0x78, 255, sequence, 1, &want[sequence - 1u], 1);
        send_sds(s, &ud);
        ok = ok && notices(s) == before + (n == 254u ? 1u : 0u);
    }
    ok = ok && strstr(s->log, "part=254/255 received=255 complete") != NULL && strcmp(last(s)->text_message, want) == 0;
    session_close(s);
    return ok;
}

int
main(void) {
    dsd_decode_clock_use_test(1000000000ULL);
    int passed = 0, total = 0;
#define RUN(fn)                                                                                                        \
    do {                                                                                                               \
        total++;                                                                                                       \
        if (fn()) {                                                                                                    \
            DSD_FPRINTF(stderr, "PASS: " #fn "\n");                                                                    \
            passed++;                                                                                                  \
        } else {                                                                                                       \
            DSD_FPRINTF(stderr, "FAIL: " #fn "\n");                                                                    \
        }                                                                                                              \
    } while (0)
    RUN(test_pid_extension);
    RUN(test_type4_shorter_than_pid);
    RUN(test_tl_message_types);
    RUN(test_fixed_user_data);
    RUN(test_type3_elements);
    RUN(test_eight_bit_schemes);
    RUN(test_undecoded_schemes);
    RUN(test_gsm7_seven_characters);
    RUN(test_location_system);
    RUN(test_udh_single);
    RUN(test_udh_named);
    RUN(test_udh_part);
    RUN(test_udh_seven_bit);
    RUN(test_notice_forms);
    RUN(test_notice_reports);
    RUN(test_notice_forward_address);
    RUN(test_notice_worst_case);
    RUN(test_notice_fixed_user_data);
    RUN(test_notice_short_report);
    RUN(test_udh_concat_text);
    RUN(test_udh_concat_named);
    RUN(test_concat_schemes_apart);
    RUN(test_concat_route_in_key);
    RUN(test_concat_unresolved_recipient);
    RUN(test_concat_payload_pids);
    RUN(test_udh_concat_reception_changed);
    RUN(test_udh_concat_unproven_carrier);
    RUN(test_concat_reference_encodings);
    RUN(test_concat_changed_total);
    RUN(test_concat_eviction);
    RUN(test_text_bound);
    RUN(test_type3_repeated);
    RUN(test_status_reserved_party);
    RUN(test_data_reserved_party_summary);
    RUN(test_udh_text_width);
    RUN(test_udh_concat_other_element);
    RUN(test_udh_longest_header);
    RUN(test_lip_notice_addressing);
    RUN(test_charset_unknown_scheme);
    RUN(test_udh_concat_bad_fcs);
    RUN(test_status_addressing);
    RUN(test_concat_extended_payload_pid);
    RUN(test_udh_concat_timestamp);
    RUN(test_udh_concat_scan_switch);
    RUN(test_concat_route_extension_in_key);
    RUN(test_udh_single_ends_pending);
    RUN(test_udh_concat_named_after_full);
    RUN(test_udh_concat_255_parts);
#undef RUN
    dsd_decode_clock_use_system();
    DSD_FPRINTF(stderr, "%d/%d passed\n", passed, total);
    return passed == total ? 0 : 1;
}
