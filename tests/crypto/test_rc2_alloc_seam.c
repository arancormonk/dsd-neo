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
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "rc2_test_hooks.h"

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

int
main(void) {
    int rc = 0;
    rc |= test_disarmed_seam_allocates();
    rc |= test_first_install_failure_leaves_no_key();
    rc |= test_countdown_fails_one_allocation();
    if (rc == 0) {
        printf("RC2_ALLOC_SEAM: OK\n");
    }
    return rc;
}
