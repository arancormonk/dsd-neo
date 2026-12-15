// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The Retevis AP (RC2) key schedule allocation, made to fail through the seam of crypt-rc2.c (rc2_test_hooks.h).
 * This executable compiles crypt-rc2.c itself with DSD_NEO_TEST_HOOKS, so every RC2 symbol comes from that copy.
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/rc2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "rc2_test_hooks.h"
#include "test_support.h"

static const char k_key_a[] = "736B9A9C5645288B 243AD5CB8701EF8A";

static int
expect_true(const char* label, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static dsd_state*
new_state(void) {
    return (dsd_state*)calloc(1, sizeof(dsd_state));
}

static void
drop_state(dsd_state* state) {
    if (state != NULL) {
        retevis_rc2_context_release(state);
        free(state);
    }
}

/* Disarmed, the loader allocates as usual. */
static int
test_disarmed_seam_allocates(void) {
    dsd_state* s = new_state();
    if (s == NULL) {
        return expect_true("state allocated", 0);
    }
    dsd_rc2_test_alloc_fail_after(-1);
    retevis_rc2_keystream_creation(s, k_key_a, 0);
    int rc = 0;
    rc |= expect_true("disarmed: key loaded", s->retevis_ap == 1);
    rc |= expect_true("disarmed: context held", s->rc2_context != NULL);
    drop_state(s);
    return rc;
}

/* A first install whose allocation fails leaves no key: there was none to keep. */
static int
test_first_install_failure_leaves_no_key(void) {
    dsd_state* s = new_state();
    if (s == NULL) {
        return expect_true("state allocated", 0);
    }
    dsd_rc2_test_alloc_fail_after(0);
    retevis_rc2_keystream_creation(s, k_key_a, 0);
    int rc = 0;
    rc |= expect_true("first install failure: no key", s->retevis_ap == 0);
    rc |= expect_true("first install failure: no context", s->rc2_context == NULL);
    drop_state(s);
    return rc;
}

/* The countdown lets the given number of allocations through, fails the next one, then disarms itself. */
static int
test_countdown_fails_one_allocation(void) {
    dsd_state* a = new_state();
    dsd_state* b = new_state();
    dsd_state* c = new_state();
    int rc = 0;
    if (a == NULL || b == NULL || c == NULL) {
        rc |= expect_true("states allocated", 0);
    } else {
        dsd_rc2_test_alloc_fail_after(1);
        retevis_rc2_keystream_creation(a, k_key_a, 0);
        retevis_rc2_keystream_creation(b, k_key_a, 0);
        retevis_rc2_keystream_creation(c, k_key_a, 0);
        rc |= expect_true("countdown: first allocation succeeds", a->retevis_ap == 1 && a->rc2_context != NULL);
        rc |= expect_true("countdown: second allocation fails", b->retevis_ap == 0 && b->rc2_context == NULL);
        rc |= expect_true("countdown: seam disarmed after firing", c->retevis_ap == 1 && c->rc2_context != NULL);
    }
    drop_state(a);
    drop_state(b);
    drop_state(c);
    return rc;
}

static const char k_key_b[] = "1122334455667788 99AABBCCDDEEFF11 1122334455667788 99AABBCCDDEEFF11";

/* The schedule key A gives, as the loader builds it (its bytes reversed). */
static void
schedule_of_key_a(CryptoContext* out) {
    static const unsigned char reversed[16] = {0x8A, 0xEF, 0x01, 0x87, 0xCB, 0xD5, 0x3A, 0x24,
                                               0x8B, 0x28, 0x45, 0x56, 0x9C, 0x9A, 0x6B, 0x73};
    DSD_MEMSET(out, 0, sizeof *out);
    create_keys_rc2(out, reversed, sizeof reversed);
}

static int
same_schedule(const void* got, const CryptoContext* want) {
    const CryptoContext* ctx = (const CryptoContext*)got;
    return ctx != NULL && ctx->internal_zero == want->internal_zero
           && memcmp(ctx->keys, want->keys, sizeof want->keys) == 0
           && memcmp(ctx->rc2.xkey, want->rc2.xkey, sizeof want->rc2.xkey) == 0;
}

/* Key A loaded, then key B whose schedule cannot be allocated: key A stays, whole, and nothing says B loaded. Through
   the legacy loader (one value-free line) when @p checked is 0, else the checked one (NO_MEMORY, no output). */
static int
test_replacement_keeps_earlier_key(int checked) {
    const char* how = checked ? "checked" : "legacy";
    char label[96];
    CryptoContext want;
    schedule_of_key_a(&want);
    dsd_state* s = new_state();
    if (s == NULL) {
        return expect_true("state allocated", 0);
    }
    dsd_rc2_test_alloc_fail_after(-1);
    retevis_rc2_keystream_creation(s, k_key_a, 0);
    const void* held = s->rc2_context;
    int rc = 0;
    DSD_SNPRINTF(label, sizeof label, "%s: key A loaded", how);
    rc |= expect_true(label, s->retevis_ap == 1 && same_schedule(held, &want));

    char err[512];
    dsd_test_capture_stderr cap;
    DSD_SNPRINTF(label, sizeof label, "%s: capture", how);
    rc |= expect_true(label, dsd_test_capture_stderr_begin(&cap, "rc2_alloc_fail") == 0);
    dsd_rc2_test_alloc_fail_after(0);
    int result = DSD_KEY_LOAD_OK;
    if (checked) {
        result = retevis_rc2_key_load_checked(s, k_key_b, 0);
    } else {
        retevis_rc2_keystream_creation(s, k_key_b, 0);
    }
    (void)dsd_test_capture_stderr_end(&cap);
    DSD_SNPRINTF(label, sizeof label, "%s: read capture", how);
    rc |= expect_true(label, dsd_test_capture_stderr_read(&cap, err, sizeof err) == 0);

    if (checked) {
        DSD_SNPRINTF(label, sizeof label, "%s: result is NO_MEMORY", how);
        rc |= expect_true(label, result == DSD_KEY_LOAD_NO_MEMORY);
        DSD_SNPRINTF(label, sizeof label, "%s: prints nothing", how);
        rc |= expect_true(label, err[0] == '\0');
    } else {
        DSD_SNPRINTF(label, sizeof label, "%s: one line, no load notice", how);
        rc |= expect_true(label, strcmp(err, "DMR RETEVIS AP (RC2) key allocation failed\n") == 0);
    }
    DSD_SNPRINTF(label, sizeof label, "%s: key A still on", how);
    rc |= expect_true(label, s->retevis_ap == 1);
    DSD_SNPRINTF(label, sizeof label, "%s: key A's context kept", how);
    rc |= expect_true(label, s->rc2_context == held && same_schedule(s->rc2_context, &want));
    if (rc != 0) {
        DSD_FPRINTF(stderr, "%s: captured \"%s\"\n", how, err);
    }

    /* The seam fired once: key B loads now. */
    retevis_rc2_keystream_creation(s, k_key_b, 0);
    DSD_SNPRINTF(label, sizeof label, "%s: key B loads afterwards", how);
    rc |= expect_true(label, s->retevis_ap == 1 && s->rc2_context != NULL && !same_schedule(s->rc2_context, &want));
    drop_state(s);
    return rc;
}

/* A checked first install whose allocation fails loads nothing and prints nothing. */
static int
test_checked_first_install_failure(void) {
    dsd_state* s = new_state();
    if (s == NULL) {
        return expect_true("state allocated", 0);
    }
    char err[512];
    dsd_test_capture_stderr cap;
    int rc = expect_true("first install capture", dsd_test_capture_stderr_begin(&cap, "rc2_first_fail") == 0);
    dsd_rc2_test_alloc_fail_after(0);
    const int result = retevis_rc2_key_load_checked(s, k_key_a, 0);
    (void)dsd_test_capture_stderr_end(&cap);
    rc |= expect_true("first install read", dsd_test_capture_stderr_read(&cap, err, sizeof err) == 0);
    rc |= expect_true("checked first install: NO_MEMORY", result == DSD_KEY_LOAD_NO_MEMORY);
    rc |= expect_true("checked first install: no key", s->retevis_ap == 0 && s->rc2_context == NULL);
    rc |= expect_true("checked first install: prints nothing", err[0] == '\0');
    drop_state(s);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_disarmed_seam_allocates();
    rc |= test_first_install_failure_leaves_no_key();
    rc |= test_countdown_fails_one_allocation();
    rc |= test_replacement_keeps_earlier_key(0);
    rc |= test_replacement_keeps_earlier_key(1);
    rc |= test_checked_first_install_failure();
    if (rc == 0) {
        printf("RC2_ALLOC_SEAM: OK\n");
    }
    return rc;
}
