// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Test seam of src/crypto/crypt-rc2.c, compiled in only with DSD_NEO_TEST_HOOKS: a test that compiles that file
   itself (and so never takes the crypto library's own copy) can make a key schedule allocation fail. */

#ifndef DSD_NEO_TESTS_CRYPTO_RC2_TEST_HOOKS_H
#define DSD_NEO_TESTS_CRYPTO_RC2_TEST_HOOKS_H

#ifdef __cplusplus
extern "C" {
#endif

/** Let @p after more Retevis AP (RC2) key schedule allocations succeed, then fail the next one, once; -1 disarms. */
void dsd_rc2_test_alloc_fail_after(int after);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_CRYPTO_RC2_TEST_HOOKS_H */
