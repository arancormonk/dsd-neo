// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_RUNTIME_RR_PROVENANCE_BEFORE_H
#define DSD_NEO_TESTS_RUNTIME_RR_PROVENANCE_BEFORE_H

#include <dsd-neo/runtime/radioreference_import.h>
#include <stdio.h>

/** Writes the record @p p to @p fp as an older program does. */
void rr_provenance_emit_before(FILE* fp, const dsd_rr_provenance* p);
/** Reads the record @p fp to @p out, zero-filled by the caller, as an older program does. @return 0, or -1. */
int rr_provenance_parse_before(FILE* fp, dsd_rr_provenance* out);

#endif /* DSD_NEO_TESTS_RUNTIME_RR_PROVENANCE_BEFORE_H */
