// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Focused checks for X2-TDMA sync constants and dispatch routing.
 */

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

#include <assert.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/frame.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/protocol/x2tdma/x2tdma.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dsd_dispatch_matches_x2tdma(int synctype);
dsd_frame_verdict dsd_dispatch_handle_x2tdma(dsd_opts* opts, dsd_state* state);

static int close_calls;
static int close_protocol_synctype = DSD_SYNC_NONE;
static int data_calls;
static int open_calls;
static int print_calls;
static int voice_calls;
/* What the data decoder does: whether it names a slot, and which. */
static int data_names_slot = 1;
static int data_slot;

static void
reset_calls(void) {
    close_calls = 0;
    close_protocol_synctype = DSD_SYNC_NONE;
    data_calls = 0;
    open_calls = 0;
    print_calls = 0;
    voice_calls = 0;
    data_names_slot = 1;
    data_slot = 0;
}

void
printFrameInfo(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    print_calls++;
}

/* The capture opener the dispatcher called on every sync before issue #661, kept with its counter so this harness also
   links and runs against that revision: the dispatcher opens nothing now, the first frame written creates the capture. */
// NOLINTNEXTLINE(misc-use-internal-linkage): main's dispatcher links against this stub.
void openMbeOutFile(dsd_opts* opts, dsd_state* state);

void
openMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    open_calls++;
}

void
closeMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    close_calls++;
    opts->mbe_out_f = NULL;
}

/* X2 closes only its own capture (issue #661); the owner filter is tested in CORE_MBE_FILE_IO. This records the
   protocol the dispatcher names and counts the close as the closer above does. */
void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    close_protocol_synctype = synctype;
    if ((slot_mask & DSD_MBE_OUT_SLOT1) != 0 && opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
}

int
processX2TDMAdata(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    data_calls++;
    if (data_names_slot) {
        state->currentslot = data_slot;
    }
    return data_names_slot;
}

void
processX2TDMAvoice(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    voice_calls++;
}

static void
test_sync_pattern_lengths(void) {
    _Static_assert(sizeof(X2TDMA_BS_DATA_SYNC) == 25U, "X2TDMA_BS_DATA_SYNC length");
    _Static_assert(sizeof(X2TDMA_BS_VOICE_SYNC) == 25U, "X2TDMA_BS_VOICE_SYNC length");
    _Static_assert(sizeof(X2TDMA_MS_DATA_SYNC) == 25U, "X2TDMA_MS_DATA_SYNC length");
    _Static_assert(sizeof(X2TDMA_MS_VOICE_SYNC) == 25U, "X2TDMA_MS_VOICE_SYNC length");
}

static void
test_synctype_helpers(void) {
    for (int synctype = DSD_SYNC_X2TDMA_DATA_POS; synctype <= DSD_SYNC_X2TDMA_DATA_NEG; synctype++) {
        assert(DSD_SYNC_IS_X2TDMA(synctype));
        assert(dsd_dispatch_matches_x2tdma(synctype));
    }

    _Static_assert(!DSD_SYNC_IS_X2TDMA(DSD_SYNC_P25P1_NEG), "P25P1 negative is not X2-TDMA");
    _Static_assert(!DSD_SYNC_IS_X2TDMA(DSD_SYNC_DSTAR_VOICE_POS), "D-STAR voice is not X2-TDMA");
    assert(!dsd_dispatch_matches_x2tdma(DSD_SYNC_P25P1_NEG));
    assert(!dsd_dispatch_matches_x2tdma(DSD_SYNC_DSTAR_VOICE_POS));
}

static void
test_voice_dispatch(void) {
    static const int voice_synctypes[] = {DSD_SYNC_X2TDMA_VOICE_NEG, DSD_SYNC_X2TDMA_VOICE_POS};

    for (size_t i = 0; i < sizeof voice_synctypes / sizeof voice_synctypes[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        reset_calls();

        opts.errorbars = 1;
        DSD_SNPRINTF(opts.mbe_out_dir, sizeof(opts.mbe_out_dir), "%s", "out");
        state.synctype = voice_synctypes[i];

        dsd_dispatch_handle_x2tdma(&opts, &state);

        assert(state.nac == 0);
        assert(strcmp(state.fsubtype, " VOICE        ") == 0);
        assert(print_calls == 1);
        /* The first frame written creates the capture; the sync opens nothing (issue #661). */
        assert(open_calls == 0);
        assert(close_calls == 0);
        assert(voice_calls == 1);
        assert(data_calls == 0);
    }
}

static void
test_data_dispatch(void) {
    static const int data_synctypes[] = {DSD_SYNC_X2TDMA_DATA_POS, DSD_SYNC_X2TDMA_DATA_NEG};

    for (size_t i = 0; i < sizeof data_synctypes / sizeof data_synctypes[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        reset_calls();

        opts.errorbars = 1;
        opts.mbe_out_f = stdout;
        state.err_str[0] = 'E';
        state.synctype = data_synctypes[i];

        dsd_dispatch_handle_x2tdma(&opts, &state);

        assert(state.nac == 0);
        assert(state.err_str[0] == '\0');
        assert(print_calls == 1);
        assert(open_calls == 0);
        assert(close_calls == 1);
        assert(DSD_SYNC_IS_X2TDMA(close_protocol_synctype));
        assert(voice_calls == 0);
        assert(data_calls == 1);
    }
}

/* B7: a data burst ends the active voice call on the timeslot its CACH names. One whose read-back was not the stream's
   names none, so the call on the timeslot left current from before goes on. */
static void
test_data_burst_ends_only_the_call_on_its_slot(void) {
    for (int names = 0; names <= 1; names++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        reset_calls();
        for (uint8_t slot = 0; slot < 2U; slot++) {
            const dsd_call_observation voice = {
                .protocol = DSD_SYNC_X2TDMA_VOICE_POS,
                .slot = slot,
                .kind = DSD_CALL_KIND_VOICE,
            };
            assert(dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_CONTINUE) > 0);
        }
        state->synctype = DSD_SYNC_X2TDMA_DATA_POS;
        state->currentslot = 1;
        data_names_slot = names;
        data_slot = 0;

        dsd_dispatch_handle_x2tdma(opts, state);

        assert(data_calls == 1);
        dsd_call_snapshot call;
        const int slot0_active = dsd_call_state_get(state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
        const int slot1_active = dsd_call_state_get(state, 1, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
        assert(slot1_active);
        assert(slot0_active == !names);
        free(state);
        free(opts);
    }
}

int
main(void) {
    test_sync_pattern_lengths();
    test_synctype_helpers();
    test_voice_dispatch();
    test_data_dispatch();
    test_data_burst_ends_only_the_call_on_its_slot();
    printf("X2TDMA_SYNC_DISPATCH: OK\n");
    return 0;
}
