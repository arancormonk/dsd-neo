// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * RUNTIME_CONFIG_USER's INI round-trip cases (issue #1027 D7), built into the same test program: what a save writes,
 * a load reads back.
 */

#ifndef DSD_NEO_TESTS_RUNTIME_CONFIG_ROUND_TRIP_TESTS_H
#define DSD_NEO_TESTS_RUNTIME_CONFIG_ROUND_TRIP_TESTS_H

/* Every round-trip case; 0 when all pass. */
int config_round_trip_tests(void);

/* The log the test program's tap captured since the last config_user_test_log_clear() (a process has one tap). */
const char* config_user_test_log(void);
void config_user_test_log_clear(void);

#endif /* DSD_NEO_TESTS_RUNTIME_CONFIG_ROUND_TRIP_TESTS_H */
