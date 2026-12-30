// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_LOCK_SEAM_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_LOCK_SEAM_H_

#include <dsd-neo/platform/file_lock.h>
#include <stdint.h>

/* What managed_share.c calls for dsd_file_lock_take() in CORE_MANAGED_SHARE_* and
   ENGINE_MANAGED_TALKGROUPS_* (tests/CMakeLists.txt). */
dsd_file_lock_status test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_LOCK_SEAM_H_ */
