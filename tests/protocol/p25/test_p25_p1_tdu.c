// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(misc-use-internal-linkage)
/*
 * Focused checks for P25 Phase 1 TDU state cleanup and status-symbol handoff.
 */

#include <assert.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int g_read_zeros_calls;
static unsigned int g_read_zeros_length;
static int g_read_zeros_initial_status_count;
static int g_status_count_after_read = 35;
static int g_get_dibit_soft_calls;
static int g_status_symbol = 3;
static int g_status_ensure_calls;
static int g_status_add_calls;
static int g_last_status_add_value;
static int g_status_classify_calls;
static int g_sm_tdu_calls;

static int
float_close(float got, float want, float epsilon) {
    float delta = got - want;
    if (delta < 0.0F) {
        delta = -delta;
    }
    return delta <= epsilon;
}

void read_zeros(dsd_opts* opts, dsd_state* state, unsigned int length, int* status_count);

void
read_zeros(dsd_opts* opts, dsd_state* state, unsigned int length, int* status_count) {
    (void)opts;
    (void)state;
    assert(status_count != NULL);
    ++g_read_zeros_calls;
    g_read_zeros_length = length;
    g_read_zeros_initial_status_count = *status_count;
    *status_count = g_status_count_after_read;
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    assert(out_soft != NULL);
    ++g_get_dibit_soft_calls;
    out_soft->reliability = 255U;
    out_soft->llr[0] = 100;
    out_soft->llr[1] = -100;
    return g_status_symbol;
}

void
p25_status_accum_ensure_started(dsd_state* state) {
    (void)state;
    ++g_status_ensure_calls;
}

void
p25_status_accum_add(dsd_state* state, int dibit_value) {
    (void)state;
    ++g_status_add_calls;
    g_last_status_add_value = dibit_value;
}

void
p25_status_accum_classify(dsd_state* state) {
    (void)state;
    ++g_status_classify_calls;
}

void
p25_sm_emit_tdu(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    ++g_sm_tdu_calls;
    assert(dsd_call_state_end(state, 0, 0.0) >= 0);
}

void
p25_crypto_reset_slot(dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    state->p25_crypto_state[slot] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_p2_audio_allowed[slot] = 0;
}

static void
reset_harness(void) {
    g_read_zeros_calls = 0;
    g_read_zeros_length = 0;
    g_read_zeros_initial_status_count = 0;
    g_status_count_after_read = 35;
    g_get_dibit_soft_calls = 0;
    g_status_symbol = 3;
    g_status_ensure_calls = 0;
    g_status_add_calls = 0;
    g_last_status_add_value = -1;
    g_status_classify_calls = 0;
    g_sm_tdu_calls = 0;
}

static void
seed_active_call_state(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1201,
        .policy_target_id = 1201,
        .ota_source_id = 24002,
        .service_options = 0x81,
        .emergency = 1,
        .priority = 1,
        .has_service_metadata = 1U,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) >= 0);
    state->currentslot = 1;
    state->payload_miP = 0x112233445566ULL;
    state->payload_algid = 0x80;
    state->payload_keyid = 0x1234;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
}

static void
assert_common_tdu_state(const dsd_opts* opts, const dsd_state* state) {
    dsd_call_snapshot call;
    (void)opts;
    assert(state->p25_p1_duid_tdu == 1U);
    assert(state->currentslot == 0);
    assert(g_status_ensure_calls == 1);
    assert(g_read_zeros_calls == 1);
    assert(g_read_zeros_length == 28U);
    assert(g_read_zeros_initial_status_count == 21);
    assert(g_get_dibit_soft_calls == 1);
    assert(g_status_add_calls == 1);
    assert(g_last_status_add_value == g_status_symbol);
    assert(g_status_classify_calls == 1);
    assert(g_sm_tdu_calls == 1);
    assert(dsd_call_state_get(state, 0, &call) == 1);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(call.kind == DSD_CALL_KIND_GROUP_VOICE);
    assert(call.ota_target_id == 1201U);
    assert(call.ota_source_id == 24002U);
    assert(call.emergency == 1U);
    assert(call.priority == 1U);
    assert(state->p25_p1_last_tdu_m > 0.0);
    assert(state->payload_miP == 0);
    assert(state->payload_algid == 0);
    assert(state->payload_keyid == 0);
    assert(state->p25_crypto_state[0] == DSD_P25_CRYPTO_UNKNOWN);
}

/* One voice chain gain serves both output formats, and its level carries across calls (issue #653): a TDU leaves it
   as it was in float output too. */
static void
test_tdu_resets_call_crypto_state_and_keeps_float_gain(void) {
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    seed_active_call_state(&opts, &state);
    opts.floating_point = 1;
    opts.audio_gain = 0.0F;
    state.aout_gain = 7.0F;

    processTDU(&opts, &state);

    assert_common_tdu_state(&opts, &state);
    assert(float_close(state.aout_gain, 7.0F, 1e-6F));
}

static void
test_tdu_preserves_gain_when_integer_output_and_reports_sync_mismatch(void) {
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    seed_active_call_state(&opts, &state);
    g_status_count_after_read = 12;
    g_status_symbol = 1;
    opts.floating_point = 0;
    opts.audio_gain = 2.25F;
    state.aout_gain = 7.0F;

    processTDU(&opts, &state);

    assert_common_tdu_state(&opts, &state);
    assert(float_close(state.aout_gain, 7.0F, 1e-6F));
}

/* #1037: the sync error is one diagnostic with its colour. From a closed line its bytes are as before; from a line a
   payload left open it starts a line of its own, the newline before the colour; the reset after it opens nothing, so the
   next diagnostic needs no separator. */
static void
test_tdu_sync_error_starts_its_own_line(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (int open_line = 0; open_line < 2; open_line++) {
        char out[256];
        char want[256];
        dsd_test_capture_stderr cap;
        reset_harness();
        seed_active_call_state(opts, state);
        g_status_count_after_read = 12;
        g_status_symbol = 1;
        assert(dsd_test_capture_stderr_begin(&cap, "p25_tdu_sync") == 0);
        if (open_line) {
            DSD_FPRINTF(stderr, " IMBE 000000 err = [0] [0] ");
        }
        processTDU(opts, state);
        DSD_DIAG_FPRINTF(stderr, "next\n");
        assert(dsd_test_capture_stderr_end(&cap) == 0);
        assert(dsd_test_capture_stderr_read(&cap, out, sizeof out) == 0);
        DSD_SNPRINTF(want, sizeof want, "%s%s*** SYNC ERROR\n%snext\n",
                     open_line ? " IMBE 000000 err = [0] [0] \n" : "", KRED, KNRM);
        if (strcmp(out, want) != 0) {
            DSD_FPRINTF(stderr, "sync error (open line %d): got \"%s\"\n", open_line, out);
            assert(0);
        }
    }
    free(state);
    free(opts);
}

int
main(void) {
    dsd_decode_clock_use_test(1234500000000ULL);
    test_tdu_resets_call_crypto_state_and_keeps_float_gain();
    test_tdu_preserves_gain_when_integer_output_and_reports_sync_mismatch();
    test_tdu_sync_error_starts_its_own_line();
    dsd_decode_clock_use_system();
    printf("P25_P1_TDU: OK\n");
    return 0;
}

// NOLINTEND(misc-use-internal-linkage)
