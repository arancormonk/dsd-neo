// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the terminal's shown-action code (ui_shown.c) reads of a frame, for tests that link neither the call state nor
 * the scan views: the "call" on both slots is dsd_state::tg_hold, and the row on air is dsd_state::lcn_freq_roll. */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_SHOWN_ACTION_STUB_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_SHOWN_ACTION_STUB_H_

#include <dsd-neo/app_control/commands.h>
#include <stddef.h>
#include <stdint.h>

/** The named call in a captured LOCKOUT_SLOT payload of @p n bytes; all zero for another size. */
dsd_app_call_action_payload shown_action_stub_call(const unsigned char* data, size_t n);
/** The named channel in a captured SCAN_HOLD_TOGGLE or SCAN_AVOID payload; all zero for another size. */
dsd_app_scan_action_payload shown_action_stub_scan(const unsigned char* data, size_t n);

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_SHOWN_ACTION_STUB_H_ */
