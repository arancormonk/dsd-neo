// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The two refresh rules that dsd_rr_refresh_build() is to replace, as the terminal and the window have them, for the
 * tests that measure it by them. Each one decides about one file and answers NULL with the new text, or the sentence
 * it shows when the file stays.
 */

#ifndef DSD_NEO_TESTS_RUNTIME_RR_LIVE_REFRESH_RULES_H
#define DSD_NEO_TESTS_RUNTIME_RR_LIVE_REFRESH_RULES_H

#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <limits.h>
#include <stddef.h>

/* rr_wizard_core.c: rr_refresh_provenance_refusal(), rr_wizard_core_begin_refresh() */
extern const char* const
    k_live_no_origin; /* the window has the same: RadioReferenceModel::refreshProvenanceRefusal() */
extern const char* const k_live_ids_incomplete; /* the window has the same, there too */
extern const char* const k_live_too_many;
/* rr_wizard_core.c: rr_refresh_complete(); the window's refreshChanText() and refreshGroupText() have the same */
extern const char* const k_live_gone;
extern const char* const k_live_shared;
extern const char* const k_live_not_made;
extern const char* const k_live_no_data;
extern const char* const k_live_no_id;
/* radio_reference_model.cpp: refreshGroupText() */
extern const char* const k_live_unknown_kind;

/** The terminal's rule: rr_wizard_core_begin_refresh() to rr_refresh_regenerate(). @p text is NULL when refused. */
const char* live_terminal_refresh(const dsd_rr_refresh_system* system, const dsd_rr_provenance* record, char** text,
                                  size_t* len);

/** For live_window_refresh(): the index holds no policy for the file. */
#define LIVE_NOT_STORED INT_MIN

/** The window's rule: refreshRow() to refreshChanText() and refreshGroupText(). @p policy is what its index holds for
 * the file; without one the record's bit says it, as rowFromMap(), newRow() and refreshRow() read it. A 0 that is
 * stored stays 0. Its way through a QString, which would replace bytes that are no UTF-8, is left out. */
const char* live_window_refresh(const dsd_rr_refresh_system* system, const dsd_rr_provenance* record, int policy,
                                char** text, size_t* len);

#endif /* DSD_NEO_TESTS_RUNTIME_RR_LIVE_REFRESH_RULES_H */
