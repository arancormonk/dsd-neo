// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Load-time key temporaries of the vendor key grammar, of the Kenwood, Anytone and static keystream loaders and of the
 * CLI's -2 installer (issue #1037). This executable compiles vendor_key_grammar.c, crypt-etc.c and tyt_bp_install.c
 * itself with DSD_NEO_TEST_WIPE_RECORDER, so every wipe in them reports its call site here; the libraries' own copies of
 * those objects are never linked. Each path asserts the exact set of wiped temporaries, that every one ends zeroed whole, and for a partial
 * parse that the wipe found material to clear.
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/runtime/log.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "argv_internal.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

/* ---- The wipe recorder (DSD_NEO_TEST_WIPE_RECORDER in safe_api.h) ---- */

typedef struct {
    char site[96]; /* "function:expression" */
    size_t size;
    size_t extent;
    int had_data;
    int zeroed;
} wipe_obs;

enum { WIPE_OBS_MAX = 256 };

static wipe_obs g_obs[WIPE_OBS_MAX];
static int g_obs_count;
static int g_obs_overflow;

/* A watched wipe (watch_wipe_text()): whether the wipe of g_watch_site found g_watch_text in the bytes it cleared. A
   buffer the code leaves uninitialized can hold stale nonzero bytes, so a revealed key's notice text is checked by its
   content, not only for nonzero bytes. */
static const char* g_watch_site;
static const char* g_watch_text;
static int g_watch_held;

static int
bytes_hold_text(const unsigned char* bytes, size_t count, const char* text) {
    const size_t n = strlen(text);
    for (size_t i = 0; n <= count && i <= count - n; i++) {
        if (memcmp(bytes + i, text, n) == 0) {
            return 1;
        }
    }
    return 0;
}

void*
dsd_test_wipe_record(const char* func, const char* expr, void* dst, size_t dst_size, size_t count) {
    unsigned char* bytes = (unsigned char*)dst;
    char site[96];
    (void)DSD_SNPRINTF(site, sizeof site, "%s:%s", func, expr);
    int had_data = 0;
    if (bytes != NULL && count <= dst_size) {
        for (size_t i = 0; i < count; i++) {
            had_data |= bytes[i] != 0U;
        }
        if (g_watch_site != NULL && strcmp(site, g_watch_site) == 0) {
            g_watch_held |= bytes_hold_text(bytes, count, g_watch_text);
        }
    }
    void* result = dsd_safe_secure_zero_impl(dst, dst_size, count);
    int zeroed = result != NULL;
    for (size_t i = 0; zeroed && i < count; i++) {
        zeroed = bytes[i] == 0U;
    }
    if (g_obs_count >= WIPE_OBS_MAX) {
        g_obs_overflow = 1;
        return result;
    }
    wipe_obs* obs = &g_obs[g_obs_count++];
    (void)DSD_SNPRINTF(obs->site, sizeof obs->site, "%s", site);
    obs->size = count;
    obs->extent = dst_size;
    obs->had_data = had_data;
    obs->zeroed = zeroed;
    return result;
}

static void
begin_path(void) {
    g_obs_count = 0;
    g_obs_overflow = 0;
}

/* Watch the wipes of @p site for @p text, the key text the path is expected to format there. */
static void
watch_wipe_text(const char* site, const char* text) {
    g_watch_site = site;
    g_watch_text = text;
    g_watch_held = 0;
}

/* A wipe of the watched site ran while its buffer still held the watched text; ends the watch. */
static int
check_wiped_text(const char* path) {
    const char* site = g_watch_site != NULL ? g_watch_site : "(no watched site)";
    const int held = g_watch_held;
    g_watch_site = NULL;
    g_watch_text = NULL;
    g_watch_held = 0;
    if (!held) {
        DSD_FPRINTF(stderr, "FAIL %s: %s did not hold the key text when wiped\n", path, site);
        return 1;
    }
    return 0;
}

static int
site_in(const char* site, const char* const* want, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(site, want[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The path's wipes are exactly @p want (as a set), each one zeroed the whole object it named. */
static int
check_wipes(const char* path, const char* const* want, size_t n) {
    int rc = 0;
    if (g_obs_overflow) {
        DSD_FPRINTF(stderr, "FAIL %s: too many wipes recorded\n", path);
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        int seen = 0;
        for (int j = 0; j < g_obs_count; j++) {
            seen |= strcmp(g_obs[j].site, want[i]) == 0;
        }
        if (!seen) {
            DSD_FPRINTF(stderr, "FAIL %s: %s not wiped\n", path, want[i]);
            rc = 1;
        }
    }
    for (int j = 0; j < g_obs_count; j++) {
        const wipe_obs* obs = &g_obs[j];
        if (!site_in(obs->site, want, n)) {
            DSD_FPRINTF(stderr, "FAIL %s: unexpected wipe %s\n", path, obs->site);
            rc = 1;
        }
        if (!obs->zeroed) {
            DSD_FPRINTF(stderr, "FAIL %s: %s not zero after its wipe\n", path, obs->site);
            rc = 1;
        }
        if (obs->extent != (size_t)-1 && obs->size != obs->extent) {
            DSD_FPRINTF(stderr, "FAIL %s: %s wiped %zu of %zu bytes\n", path, obs->site, obs->size, obs->extent);
            rc = 1;
        }
    }
    return rc;
}

/* A partial parse left material in @p site, and its wipe cleared it. */
static int
check_had_data(const char* path, const char* site) {
    for (int j = 0; j < g_obs_count; j++) {
        if (strcmp(g_obs[j].site, site) == 0 && g_obs[j].had_data) {
            return 0;
        }
    }
    DSD_FPRINTF(stderr, "FAIL %s: %s held no material when wiped\n", path, site);
    return 1;
}

/* Every wipe of @p site in the path cleared exactly @p want bytes, and there was one: the size the code asked for, checked
   whether or not the compiler knew the object's extent. */
static int
check_wipe_size(const char* path, const char* site, size_t want) {
    int seen = 0;
    int rc = 0;
    for (int j = 0; j < g_obs_count; j++) {
        if (strcmp(g_obs[j].site, site) != 0) {
            continue;
        }
        seen = 1;
        if (g_obs[j].size != want) {
            DSD_FPRINTF(stderr, "FAIL %s: %s wiped %zu bytes, want %zu\n", path, site, g_obs[j].size, want);
            rc = 1;
        }
    }
    if (!seen) {
        DSD_FPRINTF(stderr, "FAIL %s: %s not wiped\n", path, site);
        rc = 1;
    }
    return rc;
}

static int
expect_int(const char* path, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: result %d, want %d\n", path, got, want);
        return 1;
    }
    return 0;
}

#define WANT(...) (const char* const[]){__VA_ARGS__}, sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)

/* ---- Kenwood (-9) ---- */

#define KENWOOD_WIPES                                                                                                  \
    "dsd_vendor_key_parse_kenwood:&value", "ken_dmr_scrambler_key_load_checked:&key",                                  \
        "ken_dmr_scrambler_key_load_checked:&lfsr", "ken_dmr_scrambler_key_load_checked:&bit",                         \
        "ken_dmr_scrambler_key_load_checked:key_text"
/* A load wipes the shared static keystream first, whichever of the three keys held it (issue #991); a refusal leaves it. */
#define TAKE_OVER_WIPE   "static_ks_take_over:state->static_ks_bits"
#define KENWOOD_OK_WIPES KENWOOD_WIPES, TAKE_OVER_WIPE

static int
test_kenwood(dsd_state* state) {
    int rc = 0;
    begin_path();
    rc |= expect_int("kenwood ok", ken_dmr_scrambler_key_load_checked(state, "12345", 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("kenwood ok", WANT(KENWOOD_OK_WIPES));
    rc |= check_wipe_size("kenwood ok", TAKE_OVER_WIPE, sizeof state->static_ks_bits);
    rc |= check_had_data("kenwood ok", "ken_dmr_scrambler_key_load_checked:&key");

    /* --show-keys: the notice text holds the key, and its wipe clears it. */
    begin_path();
    watch_wipe_text("ken_dmr_scrambler_key_load_checked:key_text", "12345");
    rc |= expect_int("kenwood reveal", ken_dmr_scrambler_key_load_checked(state, "12345", 1), DSD_KEY_LOAD_OK);
    rc |= check_wipes("kenwood reveal", WANT(KENWOOD_OK_WIPES));
    rc |= check_had_data("kenwood reveal", TAKE_OVER_WIPE);
    rc |= check_wiped_text("kenwood reveal");

    begin_path();
    rc |= expect_int("kenwood over", ken_dmr_scrambler_key_load_checked(state, "40000", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("kenwood over", WANT(KENWOOD_WIPES));
    rc |= check_had_data("kenwood over", "dsd_vendor_key_parse_kenwood:&value");

    begin_path();
    rc |= expect_int("kenwood partial", ken_dmr_scrambler_key_load_checked(state, "123x", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("kenwood partial", WANT(KENWOOD_WIPES));
    rc |= check_had_data("kenwood partial", "dsd_vendor_key_parse_kenwood:&value");

    begin_path();
    ken_dmr_scrambler_keystream_creation(state, "77 7", 0);
    rc |= check_wipes("kenwood legacy refused", WANT(KENWOOD_WIPES));
    rc |= check_had_data("kenwood legacy refused", "dsd_vendor_key_parse_kenwood:&value");
    return rc;
}

/* ---- Anytone (-A) ---- */

#define HEX16_WIPES "dsd_vendor_key_parse_hex16:&value", "dsd_vendor_key_parse_hex16:&nibble"
#define ANYTONE_WIPES                                                                                                  \
    HEX16_WIPES, "anytone_bp_key_load_checked:&key", "anytone_bp_key_load_checked:&kperm",                             \
        "anytone_bp_key_load_checked:&nib1", "anytone_bp_key_load_checked:&nib2", "anytone_bp_key_load_checked:&nib3", \
        "anytone_bp_key_load_checked:&nib4", "anytone_bp_key_load_checked:key_text"
#define ANYTONE_OK_WIPES ANYTONE_WIPES, TAKE_OVER_WIPE

static int
test_anytone(dsd_state* state) {
    int rc = 0;
    begin_path();
    rc |= expect_int("anytone ok", anytone_bp_key_load_checked(state, "0x1A2B", 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("anytone ok", WANT(ANYTONE_OK_WIPES));
    rc |= check_wipe_size("anytone ok", TAKE_OVER_WIPE, sizeof state->static_ks_bits);
    rc |= check_had_data("anytone ok", TAKE_OVER_WIPE); /* the Kenwood keystream before it */
    rc |= check_had_data("anytone ok", "anytone_bp_key_load_checked:&kperm");

    begin_path();
    watch_wipe_text("anytone_bp_key_load_checked:key_text", "0x1A2B");
    rc |= expect_int("anytone reveal", anytone_bp_key_load_checked(state, "0x1A2B", 1), DSD_KEY_LOAD_OK);
    rc |= check_wipes("anytone reveal", WANT(ANYTONE_OK_WIPES));
    rc |= check_wiped_text("anytone reveal");

    begin_path();
    rc |= expect_int("anytone over", anytone_bp_key_load_checked(state, "12345", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("anytone over", WANT(ANYTONE_WIPES));
    rc |= check_had_data("anytone over", "dsd_vendor_key_parse_hex16:&value");

    begin_path();
    rc |= expect_int("anytone partial", anytone_bp_key_load_checked(state, "1A2z", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("anytone partial", WANT(ANYTONE_WIPES));
    rc |= check_had_data("anytone partial", "dsd_vendor_key_parse_hex16:&value");

    begin_path();
    anytone_bp_keystream_creation(state, "1A2B 3", 0);
    rc |= check_wipes("anytone legacy refused", WANT(ANYTONE_WIPES));
    return rc;
}

/* ---- Static keystream (-S) ---- */

#define STATIC_PARSE_WIPES                                                                                             \
    "static_ks_decimal_u32:&value", "static_ks_hex_bytes:&hi", "static_ks_hex_bytes:&nib",                             \
        "dsd_static_ks_spec_parse:spec", "dmr_static_spec_parse_bits:&spec",                                           \
        "straight_mod_xor_key_load_checked:parsed_bits"
#define STATIC_OK_WIPES                                                                                                \
    STATIC_PARSE_WIPES, TAKE_OVER_WIPE, "dmr_static_spec_parse_bits:ks_unpacked", "straight_ks_announce:&out",         \
        "straight_ks_announce:packed_ks", "straight_ks_announce:ks_text"
#define STATIC_SHAPE_WIPES                                                                                             \
    "dsd_static_ks_spec_parse:spec", "dmr_static_spec_parse_bits:&spec", "straight_mod_xor_key_load_checked:parsed_bits"
#define STATIC_EMPTY_WIPES "dmr_static_spec_parse_bits:&spec", "straight_mod_xor_key_load_checked:parsed_bits"

static int
static_load_shown(dsd_state* state, const char* spec, int show_keys, int* reason) {
    begin_path();
    return straight_mod_xor_key_load_checked(state, spec, show_keys, reason);
}

static int
static_load(dsd_state* state, const char* spec, int* reason) {
    return static_load_shown(state, spec, 0, reason);
}

static int
test_static_ok(dsd_state* state) {
    int rc = 0;
    int reason = -1;
    rc |= expect_int("static ok", static_load(state, "49:1A2B3C4D5E6F70", &reason), DSD_KEY_LOAD_OK);
    rc |= check_wipes("static ok", WANT(STATIC_OK_WIPES));
    rc |= check_wipe_size("static ok", TAKE_OVER_WIPE, sizeof state->static_ks_bits);
    rc |= check_had_data("static ok", TAKE_OVER_WIPE);
    rc |= check_had_data("static ok", "straight_ks_announce:packed_ks");
    rc |= check_had_data("static ok", "dmr_static_spec_parse_bits:ks_unpacked");
    rc |= check_had_data("static ok", "straight_mod_xor_key_load_checked:parsed_bits");

    rc |= expect_int("static framed", static_load(state, "49:1A2B3C4D5E6F70:3:7", &reason), DSD_KEY_LOAD_OK);
    rc |= check_wipes("static framed", WANT(STATIC_OK_WIPES));

    watch_wipe_text("straight_ks_announce:ks_text", "1A2B3C4D5E6F");
    rc |= expect_int("static reveal", static_load_shown(state, "49:1A2B3C4D5E6F70", 1, &reason), DSD_KEY_LOAD_OK);
    rc |= check_wipes("static reveal", WANT(STATIC_OK_WIPES));
    rc |= check_wiped_text("static reveal");
    return rc;
}

static int
test_static_refused(dsd_state* state) {
    int rc = 0;
    int reason = 0;
    rc |= expect_int("static shape", static_load(state, "zz", &reason), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("static shape reason", reason, DSD_STATIC_KS_SHAPE);
    rc |= check_wipes("static shape", WANT(STATIC_SHAPE_WIPES));
    rc |= check_had_data("static shape", "dsd_static_ks_spec_parse:spec");

    rc |= expect_int("static bad hex", static_load(state, "49:1A2Bzz", &reason), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("static bad hex reason", reason, DSD_STATIC_KS_BAD_HEX);
    rc |= check_wipes("static bad hex", WANT(STATIC_PARSE_WIPES));
    rc |= check_had_data("static bad hex", "dmr_static_spec_parse_bits:&spec");

    rc |= expect_int("static short", static_load(state, "49:1A2B", &reason), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("static short reason", reason, DSD_STATIC_KS_HEX_SHORT);
    rc |= check_wipes("static short", WANT(STATIC_PARSE_WIPES));
    rc |= check_had_data("static short", "dmr_static_spec_parse_bits:&spec");

    rc |= expect_int("static offset", static_load(state, "49:1A2B3C4D5E6F70:3x", &reason), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("static offset reason", reason, DSD_STATIC_KS_OFFSET);
    rc |= check_wipes("static offset", WANT("static_ks_decimal_u32:&value", STATIC_SHAPE_WIPES));
    rc |= check_had_data("static offset", "static_ks_decimal_u32:&value");

    /* The length is the only number read here, so its failed parse alone must clear the accumulator. */
    rc |= expect_int("static length", static_load(state, "49x:1A2B3C4D5E6F70", &reason), DSD_KEY_LOAD_INVALID);
    rc |= expect_int("static length reason", reason, DSD_STATIC_KS_LENGTH);
    rc |= check_wipes("static length", WANT("static_ks_decimal_u32:&value", STATIC_SHAPE_WIPES));
    rc |= check_had_data("static length", "static_ks_decimal_u32:&value");

    rc |= expect_int("static empty", static_load(state, "", &reason), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("static empty", WANT(STATIC_EMPTY_WIPES));

    begin_path();
    straight_mod_xor_keystream_creation(state, "49:1A2B", 0);
    rc |= check_wipes("static legacy refused", WANT(STATIC_PARSE_WIPES));
    return rc;
}

/* The Vertex importer's entry: the caller owns @p out_bits and wipes them. */
static int
test_static_spec_entry(void) {
    uint8_t bits[882];
    int mod = 0;
    int mode = 0;
    int off = 0;
    int step = 0;
    char err[128];
    int rc = 0;
    begin_path();
    rc |= expect_int("spec entry ok",
                     dmr_parse_static_keystream_spec("16:A5A5", bits, &mod, &mode, &off, &step, err, sizeof err), 1);
    rc |= check_wipes("spec entry ok",
                      WANT("static_ks_decimal_u32:&value", "static_ks_hex_bytes:&hi", "static_ks_hex_bytes:&nib",
                           "dsd_static_ks_spec_parse:spec", "dmr_static_spec_parse_bits:&spec",
                           "dmr_static_spec_parse_bits:ks_unpacked"));
    DSD_MEMSET(bits, 0, sizeof bits);
    return rc;
}

/* ---- The CLI value pass: dsd_vendor_key_check() ---- */

#define AP_RUN_WIPE "dsd_vendor_ap_key_parse_hex_run:&nibble"

static int
check_kind(const char* path, dsd_vendor_key_kind kind, const char* text, int want_rc, const char* const* want, size_t n,
           const char* had) {
    int rc = 0;
    begin_path();
    rc |= expect_int(path, dsd_vendor_key_check(kind, text, NULL), want_rc);
    rc |= check_wipes(path, want, n);
    if (had != NULL) {
        rc |= check_had_data(path, had);
    }
    return rc;
}

static int
test_value_pass(void) {
    static const char k_ep[] = "0123456789ABCDEF 0123456789ABCDEF";
    static const char k_ap[] = "1111111111111111222222222222222211111111111111112222222222222222";
    int rc = 0;
    rc |= check_kind("check ep ok", DSD_VENDOR_KEY_TYT_EP, k_ep, 0,
                     WANT("dsd_vendor_key_check:words", "dsd_vendor_key_parse_tyt_ep:&parsed", AP_RUN_WIPE),
                     "dsd_vendor_key_check:words");
    rc |= check_kind("check ep partial", DSD_VENDOR_KEY_TYT_EP, "0123456789zz", -1,
                     WANT("dsd_vendor_key_check:words", "dsd_vendor_key_parse_tyt_ep:&parsed", AP_RUN_WIPE),
                     "dsd_vendor_key_parse_tyt_ep:&parsed");
    rc |= check_kind("check ap ok", DSD_VENDOR_KEY_TYT_AP, k_ap, 0, WANT("dsd_vendor_key_check:&parsed", AP_RUN_WIPE),
                     "dsd_vendor_key_check:&parsed");
    rc |= check_kind("check ap length", DSD_VENDOR_KEY_RETEVIS_AP, "111111111111111111111111111111111", -1,
                     WANT("dsd_vendor_key_check:&parsed", AP_RUN_WIPE), "dsd_vendor_key_check:&parsed");
    rc |= check_kind("check kenwood ok", DSD_VENDOR_KEY_KENWOOD, "321", 0,
                     WANT("dsd_vendor_key_check:&value", "dsd_vendor_key_parse_kenwood:&value"),
                     "dsd_vendor_key_check:&value");
    rc |= check_kind("check kenwood partial", DSD_VENDOR_KEY_KENWOOD, "32a", -1,
                     WANT("dsd_vendor_key_check:&value", "dsd_vendor_key_parse_kenwood:&value"),
                     "dsd_vendor_key_parse_kenwood:&value");
    rc |= check_kind("check tyt bp ok", DSD_VENDOR_KEY_TYT_BP, "BEEF", 0,
                     WANT("dsd_vendor_key_check:&value", HEX16_WIPES), "dsd_vendor_key_check:&value");
    rc |= check_kind("check anytone partial", DSD_VENDOR_KEY_ANYTONE_BP, "BEEFz", -1,
                     WANT("dsd_vendor_key_check:&value", HEX16_WIPES), "dsd_vendor_key_parse_hex16:&value");
    rc |= check_kind("check static ok", DSD_VENDOR_KEY_STATIC, "8:A5", 0,
                     WANT("dsd_vendor_key_check:&spec", "static_ks_decimal_u32:&value", "static_ks_hex_bytes:&hi",
                          "static_ks_hex_bytes:&nib", "dsd_static_ks_spec_parse:spec"),
                     "dsd_vendor_key_check:&spec");
    rc |= check_kind("check static short", DSD_VENDOR_KEY_STATIC, "16:A5", -1,
                     WANT("dsd_vendor_key_check:&spec", "static_ks_decimal_u32:&value", "static_ks_hex_bytes:&hi",
                          "static_ks_hex_bytes:&nib", "dsd_static_ks_spec_parse:spec"),
                     "dsd_vendor_key_check:&spec");
    return rc;
}

/* ---- The CLI's -2 installer (tyt_bp_install.c) ---- */

/* The installer's notice (this executable links no runtime library). */
static char g_notice[256];

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    (void)level;
    va_list ap;
    va_start(ap, format);
    (void)DSD_VSNPRINTF(g_notice, sizeof g_notice, format, ap);
    va_end(ap);
}

#define TYT_BP_HAND_BACK_WIPES                                                                                         \
    "dsd_dmr_tg_autoload_hand_back:state->dmr_tg_autoload.baseline",                                                   \
        "dsd_dmr_tg_autoload_hand_back:state->dmr_tg_autoload.installed",                                              \
        "dsd_dmr_tg_autoload_hand_back:state->dmr_tg_autoload.baseline_flags",                                         \
        "dsd_dmr_tg_autoload_hand_back:state->dmr_tg_autoload.installed_flags"
#define TYT_BP_OK_WIPES                                                                                                \
    HEX16_WIPES, TYT_BP_HAND_BACK_WIPES, "dsd_cli_install_tyt_bp:&key", "dsd_cli_install_tyt_bp:key_text"

static int
test_tyt_bp(dsd_state* state) {
    int rc = 0;
    /* --show-keys: the notice text holds the key, and both copies are wiped whole. */
    state->tyt_bp = 0;
    state->H = 0ULL;
    begin_path();
    watch_wipe_text("dsd_cli_install_tyt_bp:key_text", "0xBEEF");
    rc |= expect_int("-2 reveal", dsd_cli_install_tyt_bp("BEEF", 1, state), 1);
    rc |= check_wipes("-2 reveal", WANT(TYT_BP_OK_WIPES));
    rc |= check_wipe_size("-2 reveal", "dsd_cli_install_tyt_bp:&key", sizeof(uint16_t));
    rc |= check_wipe_size("-2 reveal", "dsd_cli_install_tyt_bp:key_text", 16U);
    rc |= check_had_data("-2 reveal", "dsd_cli_install_tyt_bp:&key");
    rc |= check_had_data("-2 reveal", "dsd_cli_install_tyt_bp:key_text");
    rc |= check_wiped_text("-2 reveal");
    rc |= expect_int("-2 reveal installs", state->tyt_bp == 1 && state->H == 0xBEEFULL, 1);
    rc |= expect_int("-2 reveal notice", strstr(g_notice, "0xBEEF") != NULL, 1);

    /* Redacted: the same wipes. */
    state->tyt_bp = 0;
    state->H = 0ULL;
    begin_path();
    rc |= expect_int("-2 redacted", dsd_cli_install_tyt_bp("0x1A2B", 0, state), 1);
    rc |= check_wipes("-2 redacted", WANT(TYT_BP_OK_WIPES));
    rc |= check_wipe_size("-2 redacted", "dsd_cli_install_tyt_bp:&key", sizeof(uint16_t));
    rc |= check_wipe_size("-2 redacted", "dsd_cli_install_tyt_bp:key_text", 16U);
    rc |= expect_int("-2 redacted installs", state->tyt_bp == 1 && state->H == 0x1A2BULL, 1);
    rc |=
        expect_int("-2 redacted notice", strstr(g_notice, "1A2B") == NULL && strstr(g_notice, "[redacted]") != NULL, 1);

    /* Refused (past 16 bits): only the parse ran, its partial value and the local key are wiped, nothing changes. */
    g_notice[0] = '\0';
    begin_path();
    rc |= expect_int("-2 refused", dsd_cli_install_tyt_bp("BEEF0", 1, state), 0);
    rc |= check_wipes("-2 refused", WANT(HEX16_WIPES, "dsd_cli_install_tyt_bp:&key"));
    rc |= check_wipe_size("-2 refused", "dsd_cli_install_tyt_bp:&key", sizeof(uint16_t));
    rc |= check_had_data("-2 refused", "dsd_vendor_key_parse_hex16:&value");
    rc |= expect_int("-2 refused keeps the key", state->tyt_bp == 1 && state->H == 0x1A2BULL, 1);
    rc |= expect_int("-2 refused prints nothing", g_notice[0] == '\0', 1);
    return rc;
}

int
main(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (state == NULL) {
        DSD_FPRINTF(stderr, "FAIL: state allocation\n");
        return 1;
    }
    int rc = 0;
    rc |= test_kenwood(state);
    rc |= test_anytone(state);
    rc |= test_static_ok(state);
    rc |= test_static_refused(state);
    rc |= test_static_spec_entry();
    rc |= test_value_pass();
    rc |= test_tyt_bp(state);
    free(state);
    if (rc == 0) {
        DSD_FPRINTF(stderr, "CRYPTO_KEY_CLEANUP_ETC: OK\n");
    }
    return rc;
}
