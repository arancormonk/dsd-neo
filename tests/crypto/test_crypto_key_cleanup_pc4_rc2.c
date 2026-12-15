// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Load-time key temporaries of the TYT EP and AP (PC4) loaders and of the Retevis AP (RC2) loader (issue #1037). This
 * executable compiles crypt-tyt.c, crypt-pc4.c, crypt-rc2.c and md2ii.c itself with DSD_NEO_TEST_WIPE_RECORDER (and
 * the RC2 allocation seam, DSD_NEO_TEST_HOOKS), so every wipe in them reports its call site here; the crypto library's
 * copies of those objects are never linked. Each path asserts the exact set of wiped temporaries, that every one ends
 * zeroed whole, and for a partial parse that the wipe found material to clear.
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/rc2.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "pc4_internal.h"
#include "rc2_test_hooks.h"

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

/* The text a reveal prints for the synthetic 32-digit test vector. */
static const char k_text_32[] = "736B9A9C5645288B243AD5CB8701EF8A";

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

/* Every wipe of @p site in the path cleared exactly @p want bytes, and there was one: the size the code asked for,
   checked even where the compiler cannot tell the object's extent (the heap RC2 context). */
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

static int
expect_true(const char* path, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL %s\n", path);
        return 1;
    }
    return 0;
}

#define WANT(...) (const char* const[]){__VA_ARGS__}, sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)

/* Synthetic keys. */
static const char k_key128[] = "736B9A9C5645288B 243AD5CB8701EF8A";
static const char k_key256[] = "0123456789ABCDEF1032547698BADCFE00112233445566778899AABBCCDDEEFF";

#define AP_RUN_WIPE     "dsd_vendor_ap_key_parse_hex_run:&nibble"

/* ---- TYT AP (PC4) ---- */

#define PC4_PARSE_WIPES "tyt_ap_pc4_key_load_checked:&parsed", AP_RUN_WIPE

static int
test_tyt_ap(dsd_state* state) {
    int rc = 0;
    begin_path();
    rc |= expect_int("pc4 128", tyt_ap_pc4_key_load_checked(state, k_key128, 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("pc4 128", WANT(PC4_PARSE_WIPES, "tyt_ap_pc4_commit_128:key1", "tyt_ap_pc4_commit_128:key2",
                                      "tyt_ap_pc4_commit_128:key_text", "pc4_tyt_set_key:&next"));
    rc |= check_had_data("pc4 128", "tyt_ap_pc4_commit_128:key2");
    rc |= check_had_data("pc4 128", "pc4_tyt_set_key:&next");

    begin_path();
    rc |= expect_int("pc4 256", tyt_ap_pc4_key_load_checked(state, k_key256, 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("pc4 256", WANT(PC4_PARSE_WIPES, "tyt_ap_pc4_commit_256:key_bytes",
                                      "tyt_ap_pc4_commit_256:key_text", "pc4_tyt_set_key:&next"));
    rc |= check_had_data("pc4 256", "tyt_ap_pc4_commit_256:key_bytes");

    /* --show-keys: the notice text holds the key, and its wipe clears it. */
    begin_path();
    watch_wipe_text("tyt_ap_pc4_commit_128:key_text", k_text_32);
    rc |= expect_int("pc4 128 reveal", tyt_ap_pc4_key_load_checked(state, k_key128, 1), DSD_KEY_LOAD_OK);
    rc |=
        check_wipes("pc4 128 reveal", WANT(PC4_PARSE_WIPES, "tyt_ap_pc4_commit_128:key1", "tyt_ap_pc4_commit_128:key2",
                                           "tyt_ap_pc4_commit_128:key_text", "pc4_tyt_set_key:&next"));
    rc |= check_wiped_text("pc4 128 reveal");

    begin_path();
    watch_wipe_text("tyt_ap_pc4_commit_256:key_text", k_key256);
    rc |= expect_int("pc4 256 reveal", tyt_ap_pc4_key_load_checked(state, k_key256, 1), DSD_KEY_LOAD_OK);
    rc |= check_wipes("pc4 256 reveal", WANT(PC4_PARSE_WIPES, "tyt_ap_pc4_commit_256:key_bytes",
                                             "tyt_ap_pc4_commit_256:key_text", "pc4_tyt_set_key:&next"));
    rc |= check_wiped_text("pc4 256 reveal");

    begin_path();
    rc |= expect_int("pc4 partial", tyt_ap_pc4_key_load_checked(state, "736B9A9C5645288Bzz", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("pc4 partial", WANT(PC4_PARSE_WIPES));
    rc |= check_had_data("pc4 partial", "tyt_ap_pc4_key_load_checked:&parsed");

    begin_path();
    rc |= expect_int("pc4 length", tyt_ap_pc4_key_load_checked(state, "736B9A9C5645288B 243AD5CB8701EF8A1", 0),
                     DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("pc4 length", WANT(PC4_PARSE_WIPES));
    rc |= check_had_data("pc4 length", "tyt_ap_pc4_key_load_checked:&parsed");

    begin_path();
    tyt_ap_pc4_keystream_creation(state, "736B zz", 0);
    rc |= check_wipes("pc4 legacy refused", WANT(PC4_PARSE_WIPES));
    return rc;
}

/* ---- TYT EP (AES-128) ---- */

static int
test_tyt_ep(dsd_state* state) {
    int rc = 0;
    begin_path();
    rc |= expect_int("ep ok", tyt_ep_aes_key_load_checked(state, k_key128, 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("ep ok", WANT("tyt_ep_aes_key_load_checked:words", "tyt_ep_aes_key_load_checked:user_key",
                                    "tyt_ep_aes_key_load_checked:input_register",
                                    "tyt_ep_aes_key_load_checked:ks_bytes", "tyt_ep_aes_key_load_checked:ks_bits",
                                    "tyt_ep_aes_key_load_checked:segments", "tyt_ep_aes_key_load_checked:key_text"));
    rc |= check_had_data("ep ok", "tyt_ep_aes_key_load_checked:user_key");

    begin_path();
    watch_wipe_text("tyt_ep_aes_key_load_checked:key_text", k_key128);
    rc |= expect_int("ep reveal", tyt_ep_aes_key_load_checked(state, k_key128, 1), DSD_KEY_LOAD_OK);
    rc |=
        check_wipes("ep reveal", WANT("tyt_ep_aes_key_load_checked:words", "tyt_ep_aes_key_load_checked:user_key",
                                      "tyt_ep_aes_key_load_checked:input_register",
                                      "tyt_ep_aes_key_load_checked:ks_bytes", "tyt_ep_aes_key_load_checked:ks_bits",
                                      "tyt_ep_aes_key_load_checked:segments", "tyt_ep_aes_key_load_checked:key_text"));
    rc |= check_wiped_text("ep reveal");

    begin_path();
    rc |= expect_int("ep refused", tyt_ep_aes_key_load_checked(state, "736B9A9C zz", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("ep refused", WANT("tyt_ep_aes_key_load_checked:words"));
    return rc;
}

/* ---- Retevis AP (RC2) ---- */

#define RC2_PARSE_WIPES                                                                                                \
    "retevis_rc2_key_load_checked:&parsed", AP_RUN_WIPE, "retevis_rc2_key_load_checked:&rc2_ctx",                      \
        "retevis_rc2_key_load_checked:key_bytes"

static int
test_rc2_loads(dsd_state* state) {
    int rc = 0;
    begin_path();
    rc |= expect_int("rc2 first 128", retevis_rc2_key_load_checked(state, k_key128, 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("rc2 first 128", WANT(RC2_PARSE_WIPES, "retevis_rc2_derive:key2", "create_keys_rc2:h4",
                                            "retevis_rc2_announce:key_text"));
    rc |= check_had_data("rc2 first 128", "create_keys_rc2:h4");
    rc |= check_had_data("rc2 first 128", "retevis_rc2_key_load_checked:&rc2_ctx");

    begin_path();
    rc |= expect_int("rc2 replace 256", retevis_rc2_key_load_checked(state, k_key256, 0), DSD_KEY_LOAD_OK);
    rc |= check_wipes("rc2 replace 256", WANT(RC2_PARSE_WIPES, "create_keys_rc2:h4", "retevis_rc2_announce:key_text",
                                              "retevis_rc2_context_release:state->rc2_context"));
    rc |= check_had_data("rc2 replace 256", "retevis_rc2_context_release:state->rc2_context");
    rc |= check_wipe_size("rc2 replace 256", "retevis_rc2_context_release:state->rc2_context", sizeof(CryptoContext));

    /* --show-keys: the notice text holds the key, and its wipe clears it. */
    begin_path();
    watch_wipe_text("retevis_rc2_announce:key_text", k_text_32);
    rc |= expect_int("rc2 reveal", retevis_rc2_key_load_checked(state, k_key128, 1), DSD_KEY_LOAD_OK);
    rc |= check_wipes("rc2 reveal",
                      WANT(RC2_PARSE_WIPES, "retevis_rc2_derive:key2", "create_keys_rc2:h4",
                           "retevis_rc2_announce:key_text", "retevis_rc2_context_release:state->rc2_context"));
    rc |= check_wiped_text("rc2 reveal");

    begin_path();
    rc |= expect_int("rc2 partial", retevis_rc2_key_load_checked(state, "736B9A9C5645288Bzz", 0), DSD_KEY_LOAD_INVALID);
    rc |= check_wipes("rc2 partial", WANT(RC2_PARSE_WIPES));
    rc |= check_had_data("rc2 partial", "retevis_rc2_key_load_checked:&parsed");

    begin_path();
    retevis_rc2_keystream_creation(state, "736B zz", 0);
    rc |= check_wipes("rc2 legacy refused", WANT(RC2_PARSE_WIPES, "retevis_rc2_context_release:state->rc2_context"));
    rc |=
        check_wipe_size("rc2 legacy refused", "retevis_rc2_context_release:state->rc2_context", sizeof(CryptoContext));
    rc |= expect_true("rc2 legacy refused releases", state->rc2_context == NULL);
    return rc;
}

/* A valid replacement whose storage cannot be allocated: the derived schedule is wiped, the earlier key stays. The
   schedule's bytes are read only while the state still holds the context they came from. */
static int
test_rc2_alloc_failure(dsd_state* state) {
    int rc = 0;
    rc |= expect_int("rc2 seed", retevis_rc2_key_load_checked(state, k_key256, 0), DSD_KEY_LOAD_OK);
    const unsigned char* held = (const unsigned char*)state->rc2_context;
    if (rc != 0 || held == NULL) {
        DSD_FPRINTF(stderr, "FAIL rc2 seed: no schedule loaded\n");
        return 1;
    }
    /* The held schedule's bytes, to show the failed load left them as they were. */
    unsigned char before[sizeof(CryptoContext)];
    DSD_MEMCPY(before, held, sizeof before);

    begin_path();
    dsd_rc2_test_alloc_fail_after(0);
    rc |= expect_int("rc2 no memory", retevis_rc2_key_load_checked(state, k_key128, 0), DSD_KEY_LOAD_NO_MEMORY);
    dsd_rc2_test_alloc_fail_after(-1);
    rc |= check_wipes("rc2 no memory", WANT(RC2_PARSE_WIPES, "retevis_rc2_derive:key2", "create_keys_rc2:h4"));
    rc |= check_had_data("rc2 no memory", "retevis_rc2_key_load_checked:&rc2_ctx");
    rc |= check_had_data("rc2 no memory", "retevis_rc2_key_load_checked:key_bytes");
    const int kept = state->rc2_context != NULL && (const unsigned char*)state->rc2_context == held;
    rc |= expect_true("rc2 no memory keeps the context", kept && state->retevis_ap == 1);
    if (kept) {
        rc |= expect_true("rc2 no memory keeps the schedule", memcmp(held, before, sizeof before) == 0);
    }
    DSD_MEMSET(before, 0, sizeof before);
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
    rc |= test_tyt_ap(state);
    rc |= test_tyt_ep(state);
    rc |= test_rc2_loads(state);
    rc |= test_rc2_alloc_failure(state);
    begin_path();
    retevis_rc2_context_release(state);
    pc4_tyt_context_wipe();
    free(state);
    if (rc == 0) {
        DSD_FPRINTF(stderr, "CRYPTO_KEY_CLEANUP_PC4_RC2: OK\n");
    }
    return rc;
}
