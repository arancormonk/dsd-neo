// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_models_checks.h"
#include "shared_profiles_checks.h"

/* The two parts that the program of shared_models_checks.cpp runs. */
void
check_shared_systems() {
    check_shared_settings();
    check_shared_ranges();
}

void
check_shared_scan_lists() {
    check_shared_profiles();
}
