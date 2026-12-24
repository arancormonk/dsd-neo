// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/state.h>
#include <stdlib.h>

#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"

static int s_cleanup_calls = 0;

/* Reserved IDs never move (state_ext.h): the analog receiver's slot (issue #522) is pinned
 * here so a renumbering fails the build, not a frontend. */
_Static_assert(DSD_STATE_EXT_DSP_ANALOG_RX == 9, "DSP analog receive owns state_ext slot 9");
_Static_assert((int)DSD_STATE_EXT_DSP_ANALOG_RX < (int)DSD_STATE_EXT_MAX, "slot 9 is inside the table");
_Static_assert(DSD_STATE_EXT_DSP_ANALOG_AUDIO == 10, "DSP analog audio owns state_ext slot 10");
_Static_assert((int)DSD_STATE_EXT_DSP_ANALOG_AUDIO < (int)DSD_STATE_EXT_MAX, "slot 10 is inside the table");
_Static_assert(DSD_STATE_EXT_DSP_ANALOG_SINK == 11, "DSP analog sinks own state_ext slot 11 (issue #633)");
_Static_assert((int)DSD_STATE_EXT_DSP_ANALOG_SINK < (int)DSD_STATE_EXT_MAX, "slot 11 is inside the table");
_Static_assert(DSD_STATE_EXT_CORE_VOICE_LEVEL == 13, "the digital voice chain's speech level owns state_ext slot 13");
_Static_assert((int)DSD_STATE_EXT_CORE_VOICE_LEVEL < (int)DSD_STATE_EXT_MAX, "slot 13 is inside the table");
_Static_assert(DSD_STATE_EXT_RUNTIME_CONFIG_INPUT == 15,
               "the [input] a replay session saves owns state_ext slot 15 (issue #743)");
_Static_assert((int)DSD_STATE_EXT_RUNTIME_CONFIG_INPUT < (int)DSD_STATE_EXT_MAX, "slot 15 is inside the table");
_Static_assert(DSD_STATE_EXT_APP_SCAN_ENTRY == 16, "app-control's waiting entry owns state_ext slot 16 (issue #644)");
_Static_assert(DSD_STATE_EXT_CORE_POSITION_FEED == 17, "the run's position feed owns state_ext slot 17 (issue #800)");
_Static_assert((int)DSD_STATE_EXT_CORE_POSITION_FEED < (int)DSD_STATE_EXT_MAX, "slot 17 is inside the table");
_Static_assert(DSD_STATE_EXT_APP_DMR_T3_VIEW == 18,
               "the snapshots' DMR Tier III channel record owns state_ext slot 18 (discussion #900)");
_Static_assert((int)DSD_STATE_EXT_APP_DMR_T3_VIEW < (int)DSD_STATE_EXT_MAX, "slot 18 is inside the table");
_Static_assert(DSD_STATE_EXT_PROTO_NXDN_DATA_CALL == 19,
               "the NXDN data call header's Type-D prefixes own state_ext slot 19 (issue #903)");
_Static_assert((int)DSD_STATE_EXT_PROTO_NXDN_DATA_CALL < (int)DSD_STATE_EXT_MAX, "slot 19 is inside the table");
_Static_assert(DSD_STATE_EXT_PROTO_EDACS_RECEPTION == 20, "the EDACS reception owns state_ext slot 20");
_Static_assert((int)DSD_STATE_EXT_PROTO_EDACS_RECEPTION < (int)DSD_STATE_EXT_MAX, "slot 20 is inside the table");
_Static_assert(DSD_STATE_EXT_PROTO_DSTAR_SLOW_DATA == 30,
               "the D-STAR slow-data assemblies own state_ext slot 30 (issue #800)");
_Static_assert((int)DSD_STATE_EXT_PROTO_DSTAR_SLOW_DATA < (int)DSD_STATE_EXT_MAX, "slot 30 is inside the table");
_Static_assert(DSD_STATE_EXT_PROTO_M17_GNSS == 31,
               "the M17 GNSS META repeat state owns state_ext slot 31 (issue #800)");
_Static_assert((int)DSD_STATE_EXT_PROTO_M17_GNSS < (int)DSD_STATE_EXT_MAX, "slot 31 is inside the table");

static void
test_cleanup_free(void* ptr) {
    s_cleanup_calls++;
    free(ptr);
}

int
main(void) {
    // dsd_state is a multi-megabyte struct; avoid Windows' default ~1MB stack.
    dsd_state* state = calloc(1, sizeof(*state));
    if (!state) {
        return 100;
    }

    void* p1 = malloc(1);
    if (!p1) {
        free(state);
        return 1;
    }

    if (dsd_state_ext_set(state, DSD_STATE_EXT_ENGINE_START_MS, p1, test_cleanup_free) != 0) {
        free(p1);
        free(state);
        return 2;
    }
    if (dsd_state_ext_get(state, DSD_STATE_EXT_ENGINE_START_MS) != p1) {
        dsd_state_ext_free_all(state);
        free(state);
        return 3;
    }
    if (s_cleanup_calls != 0) {
        dsd_state_ext_free_all(state);
        free(state);
        return 4;
    }

    void* p2 = malloc(1);
    if (!p2) {
        dsd_state_ext_free_all(state);
        free(state);
        return 5;
    }

    if (dsd_state_ext_set(state, DSD_STATE_EXT_ENGINE_START_MS, p2, test_cleanup_free) != 0) {
        free(p2);
        dsd_state_ext_free_all(state);
        free(state);
        return 6;
    }
    if (dsd_state_ext_get(state, DSD_STATE_EXT_ENGINE_START_MS) != p2) {
        dsd_state_ext_free_all(state);
        free(state);
        return 7;
    }
    if (dsd_state_ext_get_const(state, DSD_STATE_EXT_ENGINE_START_MS) != p2) {
        dsd_state_ext_free_all(state);
        free(state);
        return 71;
    }
    if (s_cleanup_calls != 1) {
        dsd_state_ext_free_all(state);
        free(state);
        return 8;
    }

    dsd_state_ext_free_all(state);
    if (s_cleanup_calls != 2) {
        free(state);
        return 9;
    }
    if (dsd_state_ext_get(state, DSD_STATE_EXT_ENGINE_START_MS) != NULL) {
        free(state);
        return 10;
    }
    if (dsd_state_ext_get_const(state, DSD_STATE_EXT_ENGINE_START_MS) != NULL) {
        free(state);
        return 101;
    }

    void* p3 = malloc(1);
    if (!p3) {
        free(state);
        return 11;
    }
    if (dsd_state_ext_set(state, (dsd_state_ext_id)DSD_STATE_EXT_MAX, p3, test_cleanup_free) != -1) {
        free(p3);
        free(state);
        return 12;
    }
    free(p3);

    /* The analog slot behaves like every other slot: owned, replaced and freed with the rest. */
    s_cleanup_calls = 0;
    void* analog = malloc(1);
    if (!analog) {
        free(state);
        return 13;
    }
    if (dsd_state_ext_set(state, DSD_STATE_EXT_DSP_ANALOG_RX, analog, test_cleanup_free) != 0) {
        free(analog);
        free(state);
        return 14;
    }
    if (dsd_state_ext_get_const(state, DSD_STATE_EXT_DSP_ANALOG_RX) != analog
        || dsd_state_ext_get(state, DSD_STATE_EXT_CORE_SOURCE_ALIAS) != NULL) {
        dsd_state_ext_free_all(state);
        free(state);
        return 15;
    }
    dsd_state_ext_free_all(state);
    if (s_cleanup_calls != 1 || dsd_state_ext_get(state, DSD_STATE_EXT_DSP_ANALOG_RX) != NULL) {
        free(state);
        return 16;
    }

    dsd_state_ext_free_all(NULL);

    free(state);
    return 0;
}
