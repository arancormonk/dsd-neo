// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Hytera OTA Encrypt, the missing-terminator control: a voice LC header encrypted under OTA Encrypt and heard without
 * its key, or with a wrong one, is read as nothing, so the voice after it opens an identity-less media epoch. When the
 * carrier goes and no terminator was heard, the engine's real noCarrier() ends that same epoch by sync loss, as it ends
 * any call whose terminator was missed. The header is dsd-fme issue #373's (public test key 00..01); the wrong key is
 * the other public test key.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dmr_bptc_test_encoder.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

static const uint8_t k_vlc1[12] = {0x32, 0x48, 0x64, 0x61, 0xF9, 0xF4, 0x15, 0x84, 0x08, 0xF1, 0xD0, 0x95};
static const uint8_t k_wrong_key[16] = {0x17, 0xBF, 0xE5, 0x9B, 0x29, 0xA0, 0x61, 0x36,
                                        0xFB, 0x7D, 0x38, 0x11, 0xFD, 0x1A, 0x49, 0x04};

/* The header through the real burst handler on slot 1, from a repeater. */
static void
send_header(dsd_opts* opts, dsd_state* state) {
    static const uint8_t reserved[3] = {0, 0, 0};
    uint8_t bits[96];
    uint8_t info[196];
    for (size_t i = 0; i < 96U; i++) {
        bits[i] = (uint8_t)((k_vlc1[i / 8U] >> (7U - i % 8U)) & 1U);
    }
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_data_burst_handler_origin(opts, state, info, 0x01U, NULL, DMR_BURST_ORIGIN_BS);
}

/* 0 when the epoch the voice opened after the unread header ends by sync loss at noCarrier(), 1 otherwise. */
static int
run_case(const uint8_t* key, const char* tag) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->aggressive_framesync = 1;
    dsd_key_set_dmr_ota(state, key);
    send_header(opts, state);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    /* The header itself published no one (the right key would publish TG 1, SRC 1000). */
    const int unread =
        dsd_call_state_get(state, 0U, &call) <= 0 || (call.ota_target_id == 0U && call.ota_source_id == 0U);

    const dsd_call_observation media = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
    DSD_MEMSET(&call, 0, sizeof call);
    int ok = unread && dsd_call_state_observe(state, &media, DSD_CALL_BOUNDARY_BEGIN) > 0
             && dsd_call_state_update_media(state, 0U, 1, 0.0) > 0 && dsd_call_state_get(state, 0U, &call) > 0
             && call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_target_id == 0U && call.ota_source_id == 0U;
    const uint64_t epoch = call.epoch;

    state->synctype = DSD_SYNC_NONE;
    noCarrier(opts, state);
    ok = ok && dsd_call_state_get(state, 0U, &call) > 0 && call.epoch == epoch && call.phase == DSD_CALL_PHASE_ENDED
         && call.end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS;
    if (!ok) {
        DSD_FPRINTF(stderr,
                    "%s: header unread %d, phase %u end reason %u epoch %llu (want unread, %llu ended by sync loss)\n",
                    tag, unread, (unsigned)call.phase, (unsigned)call.end_reason, (unsigned long long)call.epoch,
                    (unsigned long long)epoch);
    }
    freeState(state);
    free(state);
    free(opts);
    return ok ? 0 : 1;
}

int
main(void) {
    InitAllFecFunction();
    if (!dmr_test_check_reference_burst()) {
        return 100;
    }
    int failed = run_case(NULL, "no key");
    failed |= run_case(k_wrong_key, "wrong key");
    if (failed == 0) {
        DSD_FPRINTF(stdout, "ENGINE_HYTERA_OTA_SYNC_LOSS: OK\n");
    }
    return failed;
}
