// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Hytera OTA Encrypt on the burst path (--dmr-hytera-ota-key): a voice LC header or terminator whose clear reading failed
 * every check is decrypted, and used only when the result passes the exact RS(12,9) check; it is then an ordinary
 * checked LC, tagged " (OTA)". BPTC-encoded bursts go through the real burst handler, each case also with no key and
 * with a wrong key, which must behave exactly as no key. Ciphertexts are dsd-fme issue #373's and its
 * hytera_ota_unit_testing()'s (public test keys), or made here with the cipher; identities are made up.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/hytera_ota.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_off_code.h"
#include "dmr_bptc_test_encoder.h"
#include "dmr_rs_test_encoder.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int g_failed;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "FAIL line %d: %s\n", __LINE__, #cond);                                                \
            g_failed = 1;                                                                                              \
        }                                                                                                              \
    } while (0)

/* Public test keys: dsd-fme issue #373 (00..01) and hytera_ota_unit_testing() (17BF..4904). */
static const uint8_t k_key1[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t k_key2[16] = {0x17, 0xBF, 0xE5, 0x9B, 0x29, 0xA0, 0x61, 0x36,
                                   0xFB, 0x7D, 0x38, 0x11, 0xFD, 0x1A, 0x49, 0x04};
/* A canary key that shares no octet with any output expected here. */
static const uint8_t k_canary[16] = {0x9E, 0x37, 0x79, 0xB9, 0x7F, 0x4A, 0x7C, 0x15,
                                     0xF3, 0x9C, 0xC0, 0x60, 0x5C, 0xED, 0xC8, 0x34};
static const char k_canary_hex[] = "9E3779B97F4A7C15F39CC0605CEDC834";

/* On-air voice LC headers and terminators: #373 (key 1: TG 1, SRC 1000, FID 0x10, privacy) and the unit test's (key 2:
   TG 1000, SRC 900). */
static const char k_vlc1[] = "32486461F9F4158408F1D095";
static const char k_tlc1[] = "BD16405A14DDA570C3CD5225";
static const char k_vlc2[] = "DE4998491FE4DA822D5D5568";
static const char k_tlc2[] = "012F658C3F2A70A8D4766A95";
/* A terminator that reads in clear as PF 0, FLCO 0x30 and fails its check uncorrectably; under key 1 it is an exact
   terminator (FLCO 0). */
static const char k_f3[] = "30161F54206FC864D8DB7A30";
/* Voice LC headers whose clear reading is RS-correctable (a Kenwood scrambler LC and a Hytera XPT LC) and that key 1
   also decrypts to an exact codeword: clear first. */
static const char k_kenwood[] = "802040B9E0CFE835E611480D";
static const char k_xpt[] = "89688429E1CA5364C8D1D97B";

/* Heap fixtures (main()): a dsd_state is megabytes. */
static dsd_opts* g_opts;
static dsd_state* g_state;
static Event_History_I g_history[2];

static int
hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void
hex12(const char* hex, uint8_t out[12]) {
    for (size_t i = 0; i < 12U; i++) {
        out[i] = (uint8_t)((hex_nibble(hex[2U * i]) << 4) | hex_nibble(hex[2U * i + 1U]));
    }
}

/* Fresh decoder state, strict CRC, with @p key as the session's OTA key (none when NULL). */
static void
reset(const uint8_t* key) {
    dsd_state_ext_free_all(g_state);
    DSD_MEMSET(g_opts, 0, sizeof *g_opts);
    DSD_MEMSET(g_state, 0, sizeof *g_state);
    DSD_MEMSET(g_history, 0, sizeof g_history);
    g_state->event_history_s = g_history;
    init_event_history(&g_history[0], 0, 255);
    init_event_history(&g_history[1], 0, 255);
    g_state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    g_state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    g_opts->aggressive_framesync = 1;
    dsd_key_set_dmr_ota(g_state, key);
}

/* What a run printed and left: stderr, and the slot 0 call. */
typedef struct {
    char err[32768];
    char out[4096];
    int have_call;
    int phase;
    int end_reason;
    uint64_t target;
    uint64_t source;
    int crypto;
    int heard;
    uint32_t heard_id;
    int dmr_so;
    int tdma;
    /* The slot's crypto and the call's key ID evidence. */
    int pi_verified;
    int algid;
    int keyid;
    unsigned long long mi;
    int call_algid;
    int call_kid;
    int kid_evidence;
    int evidence_alg;
    int evidence_kid;
} outcome;

static void
collect(outcome* o) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    o->have_call = dsd_call_state_get(g_state, 0U, &call) > 0;
    o->phase = (int)call.phase;
    o->end_reason = call.end_reason;
    o->target = call.ota_target_id;
    o->source = call.ota_source_id;
    o->crypto = (int)call.crypto;
    o->heard = call.heard_noted;
    o->heard_id = call.heard_id;
    o->dmr_so = g_state->dmr_so;
    o->tdma = g_state->tdma_carrier;
    o->pi_verified = g_state->dmr_crypto_pi_verified[0];
    o->algid = g_state->payload_algid;
    o->keyid = g_state->payload_keyid;
    o->mi = g_state->payload_mi;
    o->call_algid = call.algid;
    o->call_kid = call.kid;
    o->kid_evidence = call.kid_evidence;
    o->evidence_alg = call.evidence_alg;
    o->evidence_kid = call.evidence_kid;
}

static int
same_outcome(const outcome* a, const outcome* b) {
    return strcmp(a->err, b->err) == 0 && a->have_call == b->have_call && a->phase == b->phase
           && a->end_reason == b->end_reason && a->target == b->target && a->source == b->source
           && strcmp(a->out, b->out) == 0 && a->crypto == b->crypto && a->heard == b->heard
           && a->heard_id == b->heard_id && a->dmr_so == b->dmr_so && a->tdma == b->tdma
           && a->pi_verified == b->pi_verified && a->algid == b->algid && a->keyid == b->keyid && a->mi == b->mi
           && a->call_algid == b->call_algid && a->call_kid == b->call_kid && a->kid_evidence == b->kid_evidence
           && a->evidence_alg == b->evidence_alg && a->evidence_kid == b->evidence_kid;
}

/* One BPTC burst of data type @p type carrying @p octets with reserved bits R = @p r_bits on slot 1, from a repeater. */
static void
send_burst(uint8_t type, const uint8_t octets[12], unsigned r_bits) {
    const uint8_t reserved[3] = {(uint8_t)(r_bits & 1U), (uint8_t)((r_bits >> 1) & 1U), (uint8_t)((r_bits >> 2) & 1U)};
    uint8_t bits[96];
    uint8_t info[196];
    for (size_t i = 0; i < 96U; i++) {
        bits[i] = (uint8_t)((octets[i / 8U] >> (7U - i % 8U)) & 1U);
    }
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    g_state->currentslot = 0;
    dmr_data_burst_handler_origin(g_opts, g_state, info, type, NULL, DMR_BURST_ORIGIN_BS);
}

static void
send_hex(uint8_t type, const char* hex) {
    uint8_t b[12];
    hex12(hex, b);
    send_burst(type, b, 0U);
}

/* An identity-less media epoch on slot 1, as voice heard without a header opens one. */
static void
open_media_epoch(void) {
    const dsd_call_observation media = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
    CHECK(dsd_call_state_observe(g_state, &media, DSD_CALL_BOUNDARY_BEGIN) > 0);
    CHECK(dsd_call_state_update_media(g_state, 0U, 1, 0.0) > 0);
}

/* The 12 octets of an LC (9 octets @p lc) with its RS(12,9) parity under @p mask (0x96 header, 0x99 terminator), then
   encrypted under @p key as data type @p type. */
static void
encrypted_lc(const uint8_t lc[9], uint8_t mask, const uint8_t key[16], uint8_t type, uint8_t out[12]) {
    uint8_t plain[12];
    DSD_MEMCPY(plain, lc, 9);
    dmr_test_encode_rs_12_9(lc, plain + 9);
    for (size_t i = 9; i < 12U; i++) {
        plain[i] ^= mask;
    }
    CHECK(dsd_hytera_ota_encrypt96(key, type, plain, out) == 0);
}

typedef void (*scenario_fn)(void);

/* The whole of the capture file @p path into @p buf (zeroed first, so it ends in a NUL), opened and removed through the
   platform file API; a read error, more than @p buf holds or a file left behind fails the run. */
static void
read_capture(const char* path, char* buf, size_t size) {
    DSD_MEMSET(buf, 0, size);
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    CHECK(f != NULL);
    if (f != NULL) {
        const size_t got = fread(buf, 1U, size - 1U, f);
        CHECK(ferror(f) == 0 && got < size - 1U);
        (void)fclose(f);
    }
    CHECK(dsd_remove_file(path) == 0);
}

/* Runs @p fn on a fresh state with @p key, stderr captured, into @p o. */
static void
run(const uint8_t* key, int show_keys, int payload, scenario_fn fn, outcome* o) {
    reset(key);
    g_opts->show_keys = show_keys;
    g_opts->payload = payload;
    char out_path[DSD_TEST_PATH_MAX];
    const int out_fd = dsd_test_mkstemp(out_path, sizeof out_path, "dmr_hytera_ota_out");
    CHECK(out_fd >= 0);
    (void)fflush(stdout);
    const int saved_out = dsd_dup(DSD_STDOUT_FILENO);
    CHECK(saved_out >= 0 && dsd_dup2(out_fd, DSD_STDOUT_FILENO) >= 0);
    dsd_close(out_fd);
    dsd_test_capture_stderr cap;
    CHECK(dsd_test_capture_stderr_begin(&cap, "dmr_hytera_ota") == 0);
    fn();
    CHECK(dsd_test_capture_stderr_end(&cap) == 0);
    read_capture(cap.path, o->err, sizeof o->err);
    (void)fflush(stdout);
    (void)dsd_dup2(saved_out, DSD_STDOUT_FILENO);
    dsd_close(saved_out);
    read_capture(out_path, o->out, sizeof o->out);
    collect(o);
}

/* ---- scenarios ---- */

static void
sc_vlc_tlc_1(void) {
    send_hex(0x01U, k_vlc1);
    send_hex(0x02U, k_tlc1);
}

static void
sc_vlc_tlc_2(void) {
    send_hex(0x01U, k_vlc2);
    send_hex(0x02U, k_tlc2);
}

static void
sc_vlc_only_1(void) {
    send_hex(0x01U, k_vlc1);
}

/* The header unread, voice heard, then exactly one terminator. */
static void
sc_media_then_tlc_1(void) {
    send_hex(0x01U, k_vlc1);
    open_media_epoch();
    send_hex(0x02U, k_tlc1);
}

static void
sc_f3_after_vlc_1(void) {
    send_hex(0x01U, k_vlc1);
    open_media_epoch();
    send_hex(0x02U, k_f3);
}

static void
sc_kenwood(void) {
    send_hex(0x01U, k_kenwood);
}

static void
sc_xpt(void) {
    send_hex(0x01U, k_xpt);
}

/* TG 1000 / SRC 900's header (key 2's plaintext) under key 1, then key 1 terminators of other shapes. */
static const uint8_t k_lc_call[9] = {0x00, 0x00, 0x00, 0x00, 0x03, 0xE8, 0x00, 0x03, 0x84};

static void
sc_protected_terminator(void) {
    uint8_t b[12];
    encrypted_lc(k_lc_call, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
    uint8_t lc[9];
    DSD_MEMCPY(lc, k_lc_call, sizeof lc);
    lc[0] = 0x80U; /* PF 1 */
    encrypted_lc(lc, 0x99U, k_key1, 2U, b);
    send_burst(0x02U, b, 0U);
}

/* An active group call, TG 1000 / SRC 900, opened by an observation (no LC: no group attributed yet). */
static void
open_named_group_call(void) {
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 1000U,
                                       .ota_source_id = 900U};
    CHECK(dsd_call_state_observe(g_state, &call, DSD_CALL_BOUNDARY_BEGIN) > 0);
}

static void
sc_named_call_matching_terminator(void) {
    uint8_t b[12];
    open_named_group_call();
    encrypted_lc(k_lc_call, 0x99U, k_key1, 2U, b);
    send_burst(0x02U, b, 0U);
}

static void
sc_named_call_other_terminator(void) {
    static const uint8_t other[9] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD1, 0x00, 0x0B, 0xB9}; /* TG 2001 / SRC 3001 */
    uint8_t b[12];
    open_named_group_call();
    encrypted_lc(other, 0x99U, k_key1, 2U, b);
    send_burst(0x02U, b, 0U);
}

static void
sc_other_parties_terminator(void) {
    uint8_t b[12];
    encrypted_lc(k_lc_call, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
    static const uint8_t other[9] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD1, 0x00, 0x0B, 0xB9}; /* TG 2001 / SRC 3001 */
    encrypted_lc(other, 0x99U, k_key1, 2U, b);
    send_burst(0x02U, b, 0U);
}

static void
sc_protected_header(void) {
    uint8_t lc[9];
    uint8_t b[12];
    DSD_MEMCPY(lc, k_lc_call, sizeof lc);
    lc[0] = 0x80U; /* PF 1 */
    encrypted_lc(lc, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
}

static void
sc_non_voice_header(void) {
    uint8_t lc[9];
    uint8_t b[12];
    DSD_MEMCPY(lc, k_lc_call, sizeof lc);
    lc[0] = 0x30U; /* FLCO 0x30: no voice channel user */
    encrypted_lc(lc, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
}

/* The decrypted word is one symbol from a codeword: RS could correct it, the exact check refuses it. */
static void
sc_decrypted_only_correctable(void) {
    uint8_t plain[12];
    uint8_t b[12];
    DSD_MEMCPY(plain, k_lc_call, 9);
    dmr_test_encode_rs_12_9(k_lc_call, plain + 9);
    for (size_t i = 9; i < 12U; i++) {
        plain[i] ^= 0x96U;
    }
    plain[4] ^= 0x10U;
    CHECK(dsd_hytera_ota_encrypt96(k_key1, 1U, plain, b) == 0);
    send_burst(0x01U, b, 0U);
}

/* Not candidates: a BPTC burst off the code, and one with R != 0 (strict and relaxed CRC). */
static void
sc_off_code(void) {
    uint8_t b[12];
    uint8_t bits[96];
    uint8_t info[196];
    static const uint8_t reserved[3] = {0, 0, 0};
    hex12(k_vlc2, b);
    for (size_t i = 0; i < 96U; i++) {
        bits[i] = (uint8_t)((b[i / 8U] >> (7U - i % 8U)) & 1U);
    }
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    CHECK(dmr_test_bptc_make_off_code(info, bits, reserved));
    g_state->currentslot = 0;
    dmr_data_burst_handler_origin(g_opts, g_state, info, 0x01U, NULL, DMR_BURST_ORIGIN_BS);
}

static void
sc_ras_strict(void) {
    uint8_t b[12];
    hex12(k_vlc2, b);
    send_burst(0x01U, b, 4U);
    hex12(k_tlc2, b);
    send_burst(0x02U, b, 4U);
}

static void
sc_ras_relaxed(void) {
    dsd_opts_set_relaxed_crc(g_opts, 1);
    sc_ras_strict();
}

/* PI, CSBK and data header bursts that key 1 encrypted (#373). */
static void
sc_other_types(void) {
    send_hex(0x00U, "71CDD802D115446728927A5F");
    send_hex(0x03U, "8D1457798E2A2050F8269143");
    send_hex(0x06U, "0020A10E8819AA8601C9E105");
}

/* A TD_LC encrypted under key 1 while a call is active: it terminates a data session, not the call. */
static void
sc_td_lc_in_call(void) {
    uint8_t b[12];
    encrypted_lc(k_lc_call, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
    static const uint8_t td[9] = {0x30, 0, 0, 0, 0, 0, 0, 0, 0};
    encrypted_lc(td, 0x99U, k_key1, 2U, b);
    send_burst(0x02U, b, 0U);
}

/* A Hytera (FID 0x68) group voice header with the privacy bit set. */
static void
sc_hytera_privacy(void) {
    static const uint8_t lc[9] = {0x00, 0x68, 0x40, 0x00, 0x03, 0xE8, 0x00, 0x03, 0x84};
    uint8_t b[12];
    encrypted_lc(lc, 0x96U, k_key1, 1U, b);
    send_burst(0x01U, b, 0U);
}

/* The same header sent in clear. */
static void
sc_hytera_privacy_clear(void) {
    static const uint8_t lc[9] = {0x00, 0x68, 0x40, 0x00, 0x03, 0xE8, 0x00, 0x03, 0x84};
    uint8_t b[12];
    DSD_MEMCPY(b, lc, 9);
    dmr_test_encode_rs_12_9(lc, b + 9);
    for (size_t i = 9; i < 12U; i++) {
        b[i] ^= 0x96U;
    }
    send_burst(0x01U, b, 0U);
}

/* The canary key's header and terminator of TG 1000 / SRC 900, with -Z. */
static void
sc_canary(void) {
    uint8_t b[12];
    encrypted_lc(k_lc_call, 0x96U, k_canary, 1U, b);
    send_burst(0x01U, b, 0U);
    encrypted_lc(k_lc_call, 0x99U, k_canary, 2U, b);
    send_burst(0x02U, b, 0U);
}

/* A clear DMRA RC4 call, #373's voice LC header and PI header in clear (TG 1, SRC 1000, privacy; ALG 0x21, key 1),
   then the same call's header repeat encrypted under key 1, a candidate any other key rejects. */
static void
sc_keyed_call_then_candidate(void) {
    send_hex(0x01U, "0010400000010003E803C100");
    send_hex(0x00U, "2110019932DC7E0000018BB6");
    send_hex(0x01U, k_vlc1);
}

/* ---- checks ---- */

static int
count(const char* text, const char* needle) {
    int n = 0;
    for (const char* at = strstr(text, needle); at != NULL; at = strstr(at + 1, needle)) {
        n++;
    }
    return n;
}

/* With no key and with @p wrong, @p fn behaves alike, -Z payload output, stdout and stderr included, with and without
   --show-keys (the OTA key is never printed either way); returns the no-key outcome without --show-keys in @p none. */
static void
check_wrong_key_is_no_key(scenario_fn fn, const uint8_t* wrong, outcome* none, const char* tag) {
    static outcome n;
    static outcome w;
    for (int show = 1; show >= 0; show--) {
        run(NULL, show, 1, fn, &n);
        run(wrong, show, 1, fn, &w);
        if (!same_outcome(&n, &w)) {
            DSD_FPRINTF(
                stderr,
                "%s, show-keys %d: a wrong key differs from no key\n--- no key\n%s\n%s\n--- wrong key\n%s\n%s\n", tag,
                show, n.err, n.out, w.err, w.out);
            g_failed = 1;
        }
        CHECK(strstr(n.err, "(OTA)") == NULL);
    }
    *none = n;
}

static void
test_published_vectors(void) {
    static outcome o;
    static outcome none;
    run(k_key1, 0, 0, sc_vlc_only_1, &o);
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(o.have_call && o.phase == DSD_CALL_PHASE_ACTIVE && o.target == 1U && o.source == 1000U);
    run(k_key1, 0, 0, sc_vlc_tlc_1, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(strstr(o.err, "(CRC ERR)") == NULL);
    CHECK(o.have_call && o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    CHECK(o.target == 1U && o.source == 1000U);
    check_wrong_key_is_no_key(sc_vlc_tlc_1, k_key2, &none, "#373 header and terminator");
    CHECK(count(none.err, "(CRC ERR)") == 2);

    run(k_key2, 0, 0, sc_vlc_tlc_2, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(o.have_call && o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    CHECK(o.target == 1000U && o.source == 900U);
    check_wrong_key_is_no_key(sc_vlc_tlc_2, k_key1, &none, "second key's header and terminator");
}

/* Without the key the header publishes no parties; voice opens an identity-less epoch, which exactly one terminator ends
   unverified. A wrong key leaves the same. */
static void
test_no_key_controls(void) {
    static outcome o;
    run(NULL, 0, 0, sc_vlc_only_1, &o);
    CHECK(!o.have_call || (o.target == 0U && o.source == 0U));
    run(NULL, 0, 0, sc_media_then_tlc_1, &o);
    CHECK(o.have_call && o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_UNVERIFIED_TERMINATOR);
    CHECK(o.target == 0U && o.source == 0U);
    static outcome w;
    run(k_key2, 0, 0, sc_media_then_tlc_1, &w);
    CHECK(same_outcome(&o, &w));
}

static void
test_terminator_shapes(void) {
    static outcome o;
    static outcome none;
    run(k_key1, 0, 0, sc_protected_terminator, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_UNVERIFIED_TERMINATOR);
    check_wrong_key_is_no_key(sc_protected_terminator, k_key2, &none, "protected terminator");

    run(k_key1, 0, 0, sc_other_parties_terminator, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    CHECK(o.target == 1000U && o.source == 900U);
    check_wrong_key_is_no_key(sc_other_parties_terminator, k_key2, &none, "terminator of other parties");

    /* Heard-group attribution, on a named group call nothing has attributed yet: only a decrypted terminator naming the
       call's own target and source attributes it. */
    run(k_key1, 0, 0, sc_named_call_matching_terminator, &o);
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    CHECK(o.heard == 1 && o.heard_id == 1000U);
    run(k_key1, 0, 0, sc_named_call_other_terminator, &o);
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    CHECK(o.heard == 0 && o.target == 1000U && o.source == 900U);

    run(k_key1, 0, 0, sc_protected_header, &o);
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(!o.have_call || (o.target == 0U && o.source == 0U));
    check_wrong_key_is_no_key(sc_protected_header, k_key2, &none, "protected header");

    run(k_key1, 0, 0, sc_non_voice_header, &o);
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(!o.have_call || (o.target == 0U && o.source == 0U));
    check_wrong_key_is_no_key(sc_non_voice_header, k_key2, &none, "non-voice header");
}

/* A clear reading that its RS correction accepts stays clear, though the key also decrypts it to an exact codeword; a
   decryption that is only RS-correctable is refused. */
static void
test_clear_first_and_exact_check(void) {
    static outcome with;
    static outcome none;
    run(NULL, 0, 0, sc_kenwood, &none);
    run(k_key1, 0, 0, sc_kenwood, &with);
    CHECK(same_outcome(&none, &with) && strstr(with.err, "(OTA)") == NULL);
    run(NULL, 0, 0, sc_xpt, &none);
    run(k_key1, 0, 0, sc_xpt, &with);
    CHECK(same_outcome(&none, &with) && strstr(with.err, "(OTA)") == NULL);
    run(k_key1, 0, 0, sc_decrypted_only_correctable, &with);
    run(NULL, 0, 0, sc_decrypted_only_correctable, &none);
    CHECK(same_outcome(&none, &with) && strstr(with.err, "(OTA)") == NULL && strstr(with.err, "(CRC ERR)") != NULL);
}

/* Off-code BPTC, R != 0 (the RAS path, strict and relaxed CRC), and every other burst type: the key changes nothing. */
static void
test_not_candidates(void) {
    static const scenario_fn fns[] = {sc_off_code, sc_ras_strict, sc_ras_relaxed, sc_other_types};
    static const char* const tags[] = {"off-code BPTC", "R != 0, strict", "R != 0, relaxed", "PI, CSBK, data header"};
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        static outcome with;
        static outcome none;
        run(NULL, 0, 0, fns[i], &none);
        run(i < 3U ? k_key2 : k_key1, 0, 0, fns[i], &with);
        if (!same_outcome(&none, &with)) {
            DSD_FPRINTF(stderr, "%s: the key changed something\n--- none\n%s\n--- key\n%s\n", tags[i], none.err,
                        with.err);
            g_failed = 1;
        }
    }
    static outcome ras;
    run(k_key2, 0, 0, sc_ras_relaxed, &ras);
    CHECK(count(ras.err, "-RAS") == 2);
}

/* With the key, the TD_LC-shaped encrypted terminator decrypts to an exact voice terminator and ends the call verified.
   Without it (or with a wrong one) its clear reading is FLCO 0x30 under FID 0x16: no TD_LC (TD_LC is FID 0x00), so it
   is not named one and resets no data session, but like every readable FLCO 0x30 it ends no call, so the call stays
   open until sync loss (issue #1077). An encrypted TD_LC decrypts to a checked TD_LC, which leaves the call. */
static void
test_td_lc_with_key(void) {
    static outcome o;
    run(k_key1, 0, 0, sc_f3_after_vlc_1, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
    static outcome none;
    check_wrong_key_is_no_key(sc_f3_after_vlc_1, k_key2, &none, "F3 terminator");
    CHECK(none.phase == DSD_CALL_PHASE_ACTIVE && strstr(none.err, "Data Terminator (TD_LC)") == NULL);

    run(k_key1, 0, 0, sc_td_lc_in_call, &o);
    CHECK(count(o.err, " (OTA)") == 2);
    CHECK(strstr(o.err, "Data Terminator (TD_LC)") != NULL);
    CHECK(o.phase == DSD_CALL_PHASE_ACTIVE && o.target == 1000U && o.source == 900U);
}

/* A rejected candidate leaves the call's crypto as no key leaves it: the slot's PI trust, ALG ID, key ID and MI, and
   the call's own key ID evidence, all from the clear checked PI header before it. */
static void
test_rejected_candidate_keeps_crypto(void) {
    static outcome none;
    check_wrong_key_is_no_key(sc_keyed_call_then_candidate, k_key2, &none, "keyed call, rejected candidate");
    CHECK(none.have_call && none.phase == DSD_CALL_PHASE_ACTIVE && none.target == 1U && none.source == 1000U);
    CHECK(none.pi_verified == 1 && none.algid == 0x21 && none.keyid == 1 && none.mi == 0x9932DC7EULL);
    CHECK(none.kid_evidence == DSD_CALL_KID_EVIDENCE_RECEIVED && none.evidence_alg == 0x21 && none.evidence_kid == 1);
    CHECK(count(none.err, "(CRC ERR)") == 1);
}

/* A decrypted Hytera (FID 0x68) header with the privacy bit set classifies its slot encrypted (D8: Hytera Basic
   Privacy voice is covered by this classification, not by a voice test). */
static void
test_hytera_privacy_classification(void) {
    static outcome o;
    run(k_key1, 0, 0, sc_hytera_privacy, &o);
    CHECK(dmr_enc_class_established_enc(g_state, 0U));
    CHECK(count(o.err, " (OTA)") == 1);
    CHECK(o.have_call && o.target == 1000U && o.source == 900U);
    CHECK((o.dmr_so & 0x40) != 0);
    CHECK(o.crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING || o.crypto == DSD_CALL_CRYPTO_ENCRYPTED);
    static outcome clear;
    run(NULL, 0, 0, sc_hytera_privacy_clear, &clear);
    CHECK(clear.crypto == o.crypto && clear.dmr_so == o.dmr_so && clear.target == o.target && clear.source == o.source);
    static outcome none;
    check_wrong_key_is_no_key(sc_hytera_privacy, k_key2, &none, "Hytera privacy header");
}

/* 1 when @p text holds the canary key whole (either case, plain or grouped by 2 or 16 digits) or any 8-digit fragment
   of it (either case). */
static int
canary_leaked(const char* text) {
    char lower[sizeof k_canary_hex];
    for (size_t i = 0; i < sizeof k_canary_hex; i++) {
        const char c = k_canary_hex[i];
        lower[i] = (char)((c >= 'A' && c <= 'F') ? c - 'A' + 'a' : c);
    }
    for (int c = 0; c < 2; c++) {
        const char* key = c == 0 ? k_canary_hex : lower;
        char frag[9];
        for (size_t i = 0; i + 8U <= 32U; i++) {
            DSD_MEMCPY(frag, key + i, 8U);
            frag[8] = '\0';
            if (strstr(text, frag) != NULL) {
                return 1;
            }
        }
        for (size_t group = 2U; group <= 16U; group += 14U) {
            char grouped[64];
            size_t w = 0;
            for (size_t i = 0; i < 32U; i++) {
                if (i != 0U && i % group == 0U) {
                    grouped[w++] = ' ';
                }
                grouped[w++] = key[i];
            }
            grouped[w] = '\0';
            if (strstr(text, grouped) != NULL) {
                return 1;
            }
        }
    }
    return 0;
}

/* The first @p n octets of RC4 keyed with @p key, no octets dropped. */
static void
test_rc4(const uint8_t* key, size_t key_len, uint8_t* out, size_t n) {
    uint8_t st[256];
    unsigned int j = 0U;
    for (unsigned int i = 0U; i < 256U; i++) {
        st[i] = (uint8_t)i;
    }
    for (unsigned int i = 0U; i < 256U; i++) {
        j = (j + st[i] + key[i % key_len]) & 0xFFU;
        const uint8_t t = st[i];
        st[i] = st[j];
        st[j] = t;
    }
    unsigned int i = 0U;
    j = 0U;
    for (size_t k = 0U; k < n; k++) {
        i = (i + 1U) & 0xFFU;
        j = (j + st[i]) & 0xFFU;
        const uint8_t t = st[i];
        st[i] = st[j];
        st[j] = t;
        out[k] = st[(st[i] + st[j]) & 0xFFU];
    }
    DSD_SECURE_ZERO(st, sizeof st);
}

/* @p in without its ANSI colour sequences, into @p out. */
static void
strip_ansi(const char* in, char* out, size_t cap) {
    size_t w = 0;
    const char* p = in;
    while (*p != '\0' && w + 1U < cap) {
        if (p[0] == '\x1b' && p[1] == '[') {
            const char* m = strchr(p + 2, 'm');
            if (m == NULL) {
                break;
            }
            p = m + 1;
            continue;
        }
        out[w++] = *p++;
    }
    out[w] = '\0';
}

/* 1 when @p text holds any 8-digit fragment (either case) of the @p n octets @p bytes written as hex. */
static int
hex_fragment_in(const char* text, const uint8_t* bytes, size_t n) {
    char hex[2U * 32U + 1U];
    for (int c = 0; c < 2; c++) {
        for (size_t i = 0; i < n && i < 32U; i++) {
            DSD_SNPRINTF(hex + 2U * i, 3U, c == 0 ? "%02X" : "%02x", bytes[i]);
        }
        for (size_t i = 0; i + 8U <= 2U * n; i++) {
            char frag[9];
            DSD_MEMCPY(frag, hex + i, 8U);
            frag[8] = '\0';
            if (strstr(text, frag) != NULL) {
                return 1;
            }
        }
    }
    return 0;
}

/* No key octet, schedule or keystream reaches stdout or stderr, with -Z and with or without --show-keys: the output is
   exactly the decrypted LCs' own diagnostics and payloads (and stdout is empty). The derived material checked: the key
   schedule's check masks and the payload keystream of both bursts. */
static void
test_secrets_stay_out_of_output(void) {
    static const char k_expected[] =
        "| Color Code=00 | VLC  \n SLOT 1 TGT=1000 SRC=900 FLCO=0x00 FID=0x00 SVC=0x00 Group Call   (OTA)\n"
        " DMR PDU Payload [00][00][00][00][03][E8][00][03][84][52][CF][72]"
        "| Color Code=00 | TLC  \n SLOT 1 TGT=1000 SRC=900 FLCO=0x00 FID=0x00 SVC=0x00 Group Call   (OTA)\n"
        " DMR PDU Payload [00][00][00][00][03][E8][00][03][84][5D][C0][7D]";
    dsd_hytera_ota_schedule sched;
    CHECK(dsd_hytera_ota_schedule_init(k_canary, &sched) == 0);
    /* The payload keystream of each burst: RC4(key || its check octets), 9 octets. */
    uint8_t keystream[2][9];
    for (uint8_t t = 1U; t <= 2U; t++) {
        uint8_t parity[3];
        dmr_test_encode_rs_12_9(k_lc_call, parity);
        uint8_t rkey[19];
        DSD_MEMCPY(rkey, k_canary, 16);
        for (size_t i = 0; i < 3U; i++) {
            rkey[16U + i] = (uint8_t)(parity[i] ^ (t == 1U ? 0x96U : 0x99U));
        }
        test_rc4(rkey, sizeof rkey, keystream[t - 1U], 9U);
        DSD_SECURE_ZERO(rkey, sizeof rkey);
    }
    for (int show = 0; show <= 1; show++) {
        static outcome o;
        static char plain_err[32768];
        run(k_canary, show, 1, sc_canary, &o);
        strip_ansi(o.err, plain_err, sizeof plain_err);
        if (strcmp(plain_err, k_expected) != 0 || o.out[0] != '\0') {
            DSD_FPRINTF(stderr, "show-keys %d: output differs:\n%s\n--- stdout\n%s\n", show, plain_err, o.out);
            g_failed = 1;
        }
        CHECK(o.phase == DSD_CALL_PHASE_ENDED && o.end_reason == DSD_CALL_END_TERMINATOR);
        const char* streams[2] = {o.err, o.out};
        for (int k = 0; k < 2; k++) {
            if (canary_leaked(streams[k]) || hex_fragment_in(streams[k], sched.check_mask, sizeof sched.check_mask)
                || hex_fragment_in(streams[k], keystream[0], 9U) || hex_fragment_in(streams[k], keystream[1], 9U)) {
                DSD_FPRINTF(stderr, "show-keys %d: key material was printed\n", show);
                g_failed = 1;
            }
        }
    }
    DSD_SECURE_ZERO(&sched, sizeof sched);
    DSD_SECURE_ZERO(keystream, sizeof keystream);
}

int
main(void) {
    InitAllFecFunction();
    if (!dmr_test_check_reference_burst()) {
        return 100;
    }
    g_opts = (dsd_opts*)calloc(1, sizeof(*g_opts));
    g_state = (dsd_state*)calloc(1, sizeof(*g_state));
    if (g_opts == NULL || g_state == NULL) {
        free(g_opts);
        free(g_state);
        return 101;
    }
    test_published_vectors();
    test_no_key_controls();
    test_terminator_shapes();
    test_clear_first_and_exact_check();
    test_not_candidates();
    test_td_lc_with_key();
    test_rejected_candidate_keeps_crypto();
    test_hytera_privacy_classification();
    test_secrets_stay_out_of_output();
    dsd_state_ext_free_all(g_state);
    free(g_state);
    free(g_opts);
    if (g_failed == 0) {
        DSD_FPRINTF(stdout, "DMR_HYTERA_OTA: OK\n");
    }
    return g_failed;
}
