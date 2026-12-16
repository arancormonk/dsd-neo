// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Load-time key temporaries of the Baofeng AP (PC5) and Connect Systems EE72 loaders (issue #1037). This executable
 * compiles crypt-pc5.c and crypt-csi72.c itself with DSD_NEO_TEST_WIPE_RECORDER, so every wipe in them reports its call
 * site here; the crypto library's copies of those objects are never linked. Each path asserts the exact set of wiped
 * temporaries, that every one ends zeroed whole, and for a partial parse that the wipe found material to clear.
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static int
expect_int(const char* path, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: result %d, want %d\n", path, got, want);
        return 1;
    }
    return 0;
}

#define WANT(...) (const char* const[]){__VA_ARGS__}, sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)

/* Synthetic keys. */
/* The text a reveal prints for the synthetic test vectors below. */
static const char k_text_32[] = "736B9A9C5645288B243AD5CB8701EF8A";
static const char k_text_ee72[] = "123456789ABCDEF012";
static const char k_pc5_128[] = "736B9A9C5645288B 243AD5CB8701EF8A";
static const char k_pc5_256[] = "0123456789ABCDEF1032547698BADCFE00112233445566778899AABBCCDDEEFF";
static const char k_ee72[] = "0x12 3456 789A BCDE F012";

/* ---- Baofeng AP (PC5) ---- */

#define PC5_LOADER_WIPES                                                                                               \
    "baofeng_ap_pc5_keystream_creation:hex", "baofeng_ap_pc5_keystream_creation:raw",                                  \
        "baofeng_ap_pc5_keystream_creation:reversed", "baofeng_ap_pc5_keystream_creation:key_text"
#define PC5_SCHEDULE_WIPES "create_keys_pc5:h4", "create_keys_pc5:numbers"

static int
pc5_load_shown(dsd_state* state, const char* text, int show_keys) {
    begin_path();
    return baofeng_ap_pc5_keystream_creation(state, text, show_keys);
}

static int
pc5_load(dsd_state* state, const char* text) {
    return pc5_load_shown(state, text, 0);
}

static int
test_pc5(dsd_state* state) {
    int rc = 0;
    rc |= expect_int("pc5 128", pc5_load(state, k_pc5_128), 0);
    rc |= check_wipes("pc5 128", WANT(PC5_LOADER_WIPES, PC5_SCHEDULE_WIPES));
    rc |= check_had_data("pc5 128", "baofeng_ap_pc5_keystream_creation:reversed");
    rc |= check_had_data("pc5 128", "create_keys_pc5:h4");
    rc |= check_had_data("pc5 128", "create_keys_pc5:numbers");

    rc |= expect_int("pc5 256", pc5_load(state, k_pc5_256), 0);
    rc |= check_wipes("pc5 256", WANT(PC5_LOADER_WIPES, PC5_SCHEDULE_WIPES));
    rc |= check_had_data("pc5 256", "baofeng_ap_pc5_keystream_creation:hex");

    /* --show-keys: the notice text holds the key, and its wipe clears it. */
    watch_wipe_text("baofeng_ap_pc5_keystream_creation:key_text", k_text_32);
    rc |= expect_int("pc5 128 reveal", pc5_load_shown(state, k_pc5_128, 1), 0);
    rc |= check_wipes("pc5 128 reveal", WANT(PC5_LOADER_WIPES, PC5_SCHEDULE_WIPES));
    rc |= check_wiped_text("pc5 128 reveal");

    watch_wipe_text("baofeng_ap_pc5_keystream_creation:key_text", k_pc5_256);
    rc |= expect_int("pc5 256 reveal", pc5_load_shown(state, k_pc5_256, 1), 0);
    rc |= check_wipes("pc5 256 reveal", WANT(PC5_LOADER_WIPES, PC5_SCHEDULE_WIPES));
    rc |= check_wiped_text("pc5 256 reveal");

    rc |= expect_int("pc5 not hex", pc5_load(state, "736B9A9Czz"), -1);
    rc |= check_wipes("pc5 not hex", WANT(PC5_LOADER_WIPES));
    rc |= check_had_data("pc5 not hex", "baofeng_ap_pc5_keystream_creation:hex");

    rc |= expect_int("pc5 length", pc5_load(state, "736B9A9C5645288B 243AD5CB8701EF8"), -1);
    rc |= check_wipes("pc5 length", WANT(PC5_LOADER_WIPES));
    rc |= check_had_data("pc5 length", "baofeng_ap_pc5_keystream_creation:hex");
    return rc;
}

/* ---- Connect Systems EE72 ---- */

#define EE72_WIPES                                                                                                     \
    "connect_systems_ee72_key_creation:hex", "connect_systems_ee72_key_creation:key",                                  \
        "connect_systems_ee72_key_creation:key_text"

static int
ee72_load_shown(dsd_state* state, const char* text, int show_keys) {
    begin_path();
    return connect_systems_ee72_key_creation(state, text, show_keys);
}

static int
ee72_load(dsd_state* state, const char* text) {
    return ee72_load_shown(state, text, 0);
}

static int
test_ee72(dsd_state* state) {
    int rc = 0;
    rc |= expect_int("ee72 ok", ee72_load(state, k_ee72), 0);
    rc |= check_wipes("ee72 ok", WANT(EE72_WIPES));
    rc |= check_had_data("ee72 ok", "connect_systems_ee72_key_creation:key");

    watch_wipe_text("connect_systems_ee72_key_creation:key_text", k_text_ee72);
    rc |= expect_int("ee72 reveal", ee72_load_shown(state, k_ee72, 1), 0);
    rc |= check_wipes("ee72 reveal", WANT(EE72_WIPES));
    rc |= check_wiped_text("ee72 reveal");

    rc |= expect_int("ee72 length", ee72_load(state, "123456789ABCDEF01"), -1);
    rc |= check_wipes("ee72 length", WANT(EE72_WIPES));
    rc |= check_had_data("ee72 length", "connect_systems_ee72_key_creation:hex");

    rc |= expect_int("ee72 not hex", ee72_load(state, "123456789zz"), -1);
    rc |= check_wipes("ee72 not hex", WANT(EE72_WIPES));
    rc |= check_had_data("ee72 not hex", "connect_systems_ee72_key_creation:hex");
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
    rc |= test_pc5(state);
    rc |= test_ee72(state);
    free(state);
    if (rc == 0) {
        DSD_FPRINTF(stderr, "CRYPTO_KEY_CLEANUP_PC5_EE72: OK\n");
    }
    return rc;
}
