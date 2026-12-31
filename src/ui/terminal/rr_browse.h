// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the two Imported Systems browsers share: rr_panel.c has the one for files of this program alone, and
 * rr_shared_browse.c the one for files shared between programs (DSD_MANAGED_SHARED).
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed. It names no curses type.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_RR_BROWSE_H_
#define DSD_NEO_SRC_UI_TERMINAL_RR_BROWSE_H_

#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/opts_fwd.h>

#include "rr_library.h"
#include "rr_wizard_core.h"

/** What "Use this system" or "Load these files" sends to the decoder. */
typedef struct {
    int adopt; /**< the whole payload; else its files alone, one command for each */
    dsd_app_rr_apply_payload payload;
} RrBrowseUse;

/** @brief Work out what using @p s sends, and ask the session on the UI thread whether it takes it.
 * @return 1; 0 when it does not, or the saved settings cannot be read, and the status line says so. */
int rr_browse_prepare(const RrLibrarySystem* s, RrBrowseUse* use);

/** @brief Send it, from any thread. With files that are shared they have to be held already (import_hold.h).
 * @return How many commands were refused. @p sent receives how many were not. */
int rr_browse_send(const RrBrowseUse* use, int* sent);

/** @brief The frame's published options, NULL before the first; read them on the UI thread, in the call that asks. */
const dsd_opts* rr_panel_frame_opts(void);

/** @brief The wizard with the account the frame's options have, made when there is none yet; NULL without memory. */
RrWizardCore* rr_panel_seeded_core(void);

/** @brief Show the panel, which draws what the wizard is at from here on. */
void rr_panel_activate(void);

/** @brief rr_panel_open_library() when the files are shared between programs. */
void rr_shared_browse_open(void);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Contexts of rr_shared_browse_open() that are not freed yet. */
int rr_shared_browse_live_contexts_for_test(void);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_RR_BROWSE_H_ */
