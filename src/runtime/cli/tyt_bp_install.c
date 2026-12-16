// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief -2, the TYT Basic Privacy key, installed from the command line (issue #1037). A file of its own so a test can
 * compile it with the wipe recorder (DSD_NEO_TEST_WIPE_RECORDER) and see each of its wipes.
 */

#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/secret_redaction.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>

#include "argv_internal.h"
#include "dsd-neo/core/state_fwd.h"

int
dsd_cli_install_tyt_bp(const char* text, int show_keys, dsd_state* state) {
    uint16_t key = 0U;
    if (dsd_vendor_key_parse_hex16(text, &key) != 0) {
        DSD_SECURE_ZERO(&key, sizeof key);
        return 0;
    }
    dsd_dmr_tg_autoload_hand_back(state);
    state->H = key;
    state->tyt_bp = 1;
    char key_text[16];
    LOG_INFO("NOTICE: DMR TYT Basic 16-bit key loaded with forced application: %s\n",
             dsd_secret_format_hex(key_text, sizeof key_text, show_keys, key, 4U, 1));
    DSD_SECURE_ZERO(&key, sizeof key);
    DSD_SECURE_ZERO(key_text, sizeof key_text);
    return 1;
}
