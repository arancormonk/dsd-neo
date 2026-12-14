// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The DMR Tier III calculator on a stream already open (oneshot_dmr_t3.c), for a test that feeds it a stream whose
 * read fails part-way (issue #1037 B23). The program runs it through dsd_cli_calc_dmr_t3_lcn_from_resolved().
 */
#ifndef DSD_NEO_SRC_RUNTIME_CLI_ONESHOT_DMR_T3_H
#define DSD_NEO_SRC_RUNTIME_CLI_ONESHOT_DMR_T3_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The calculator over the rows @p fp holds, @p name naming it in messages; returns as
 * dsd_cli_calc_dmr_t3_lcn_from_csv(), 1 for a read error. @p fp stays open. */
int dsd_cli_calc_dmr_t3_lcn_from_stream(FILE* fp, const char* name);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_RUNTIME_CLI_ONESHOT_DMR_T3_H */
