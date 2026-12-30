// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The rename() test_platform_rename_claim.c stands in for, by the names GNU ld's --wrap gives it. */

#ifndef DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_RENAME_CLAIM_H_
#define DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_RENAME_CLAIM_H_

#include "link_seam.h"

int real_rename(const char* from, const char* to) DSD_TEST_LINK_NAME(__real_rename);
int seam_rename(const char* from, const char* to) DSD_TEST_LINK_NAME(__wrap_rename);

#endif /* DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_RENAME_CLAIM_H_ */
