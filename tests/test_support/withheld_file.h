// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_WITHHELD_FILE_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_WITHHELD_FILE_H_

/* A file that is there and cannot be read now. */

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Keep the regular file @p path, a name in UTF-8, from being opened by anybody until dsd_test_give_back(), one file at a time: on
 * Windows by holding it, else by its rights. @return 0 when this user may open it all the same, as root may, with nothing
 * to give back. */
int dsd_test_withhold(const char* path);
void dsd_test_give_back(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_WITHHELD_FILE_H_ */
