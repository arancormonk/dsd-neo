// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression test for talkgroup/whitelist/TG-hold audio gating.
 *
 * Ensures dual-slot gating keeps allowed traffic audible while muting blocked
 * or non-held traffic.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

#include "../test_support/radio_policy_test.h"

static int
expect_eq(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
append_policy_group(dsd_state* st, uint32_t tg, const char* mode, const char* name, uint8_t audio, uint8_t record,
                    uint8_t stream) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(tg, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return -1;
    }
    row.audio = audio ? 1u : 0u;
    row.record = record ? 1u : 0u;
    row.stream = stream ? 1u : 0u;
    return dsd_tg_policy_append_exact(st, &row);
}

static int
seed_policy_group(dsd_state* st, uint32_t tg, const char* mode, const char* name) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(tg, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return -1;
    }
    return dsd_tg_policy_append_exact(st, &row);
}

static void
seed_active_patch_member(dsd_state* st, uint16_t sg, uint16_t wg) {
    st->p25_patch_count = 1;
    st->p25_patch_sgid[0] = sg;
    st->p25_patch_is_patch[0] = 1U;
    st->p25_patch_active[0] = 1U;
    st->p25_patch_last_update[0] = time(NULL);
    st->p25_patch_wgid_count[0] = 1U;
    st->p25_patch_wgid[0][0] = wg;
}

static void
reset_state(dsd_state* st) {
    if (!st) {
        return;
    }
    dsd_state_ext_free_all(st);
    DSD_MEMSET(st, 0, sizeof(*st));
}

static int
seed_call(dsd_state* st, uint8_t slot, int protocol, dsd_call_kind kind, uint64_t ota_target, uint64_t policy_target,
          uint64_t source) {
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = slot,
        .kind = kind,
        .ota_target_id = ota_target,
        .policy_target_id = policy_target,
        .ota_source_id = source,
        .observed_m = 1.0,
    };
    return dsd_call_state_observe(st, &observation, DSD_CALL_BOUNDARY_BEGIN);
}

static int
test_private_audio_policy(dsd_opts* opts, dsd_state* st) {
    const int protocols[] = {DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_NXDN_POS, DSD_SYNC_P25P1_POS, DSD_SYNC_P25P2_POS};
    int rc = 0;
    for (size_t protocol = 0; protocol < sizeof(protocols) / sizeof(protocols[0]); ++protocol) {
        for (uint8_t slot = 0; slot < 2; ++slot) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            st->synctype = protocols[protocol];
            st->currentslot = slot;
            rc |= expect_eq("private-policy-call",
                            seed_call(st, slot, st->synctype, DSD_CALL_KIND_PRIVATE_VOICE, 123, 123, 456), 1);
            // The companion group call has the same target, but the source RID block must not apply to it.
            rc |= expect_eq("private-policy-companion",
                            seed_call(st, slot ^ 1U, st->synctype, DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456), 1);
            for (int temporary = 0; temporary < 2; ++temporary) {
                rc |= expect_eq("private-policy-clear", dsd_tg_policy_clear(st), 0);
                rc |= expect_eq("private-source-block",
                                temporary ? dsd_tg_policy_session_avoid_add(st, 456)
                                          : seed_policy_group(st, 456, "B", "Blocked source"),
                                0);
                int muted = -1;
                int left = -1;
                int right = -1;
                rc |= expect_eq("private-source-mono", dsd_audio_group_gate_mono(opts, st, 123, 0, &muted), 0);
                rc |= expect_eq("private-source-mono-muted", muted, 1);
                rc |= expect_eq("private-source-dual",
                                dsd_audio_group_gate_dual(opts, st, 123, 123, 0, 0, &left, &right), 0);
                rc |= expect_eq("private-source-left", left, slot == 0);
                rc |= expect_eq("private-source-right", right, slot == 1);
            }
            rc |= expect_eq("private-policy-reset", dsd_tg_policy_clear(st), 0);
            opts->trunk_use_allow_list = 1;
            rc |= expect_eq("private-source-allow", seed_policy_group(st, 456, "A", "Allowed source"), 0);
            int muted = -1;
            rc |= expect_eq("private-source-allow-mono", dsd_audio_group_gate_mono(opts, st, 123, 0, &muted), 0);
            rc |= expect_eq("private-source-allow-audible", muted, 0);
        }
    }
    return rc;
}

static int
test_session_avoid_overrides_hold(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (uint8_t slot = 0; slot < 2; ++slot) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        reset_state(st);
        st->synctype = DSD_SYNC_P25P2_POS;
        st->currentslot = slot;
        st->tg_hold = 123;
        st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
        st->p25_p2_audio_allowed[slot] = 1;
        rc |= expect_eq("avoid-held-call",
                        seed_call(st, slot, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456), 1);
        rc |= expect_eq("avoid-held-add", dsd_tg_policy_session_avoid_add(st, 123), 0);
        for (int avoided = 1; avoided >= 0; --avoided) {
            int muted = -1;
            int left = -1;
            int right = -1;
            int record = -1;
            rc |= expect_eq("avoid-held-mono", dsd_audio_group_gate_mono(opts, st, 123, 0, &muted), 0);
            rc |= expect_eq("avoid-held-mono-muted", muted, avoided);
            rc |= expect_eq("avoid-held-dual", dsd_audio_group_gate_dual(opts, st, 123, 123, 0, 0, &left, &right), 0);
            rc |= expect_eq("avoid-held-left-muted", left, avoided);
            rc |= expect_eq("avoid-held-right-muted", right, avoided);
            rc |= expect_eq("avoid-held-p25-decode", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0), !avoided);
            rc |= expect_eq("avoid-held-record", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq("avoid-held-record-allowed", record, !avoided);
            dsd_tg_policy_session_avoid_clear(st);
        }
        // A held private source must not unmute an avoided destination, or vice versa.
        rc |= expect_eq("avoid-private-call",
                        seed_call(st, slot, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_PRIVATE_VOICE, 123, 123, 456), 1);
        for (uint32_t endpoint = 123; endpoint <= 456; endpoint += 333) {
            st->tg_hold = endpoint == 123 ? 456 : 123;
            rc |= expect_eq("avoid-private-add", dsd_tg_policy_session_avoid_add(st, endpoint), 0);
            rc |= expect_eq("avoid-private-decode", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0), 0);
            int record = -1;
            rc |= expect_eq("avoid-private-record", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq("avoid-private-record-blocked", record, 0);
            dsd_tg_policy_session_avoid_clear(st);
            rc |= expect_eq("avoid-private-cleared", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0), 1);
        }
    }
    return rc;
}

static int
test_call_skip_mutes_slot(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (uint8_t slot = 0; slot < 2; ++slot) {
        for (int kind = 0; kind < 4; ++kind) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            opts->trunk_tune_group_calls = opts->trunk_tune_private_calls = 1;
            st->synctype = DSD_SYNC_P25P2_POS;
            st->currentslot = slot;
            st->tg_hold = 123;
            st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
            st->p25_p2_audio_allowed[slot] = 1;
            const uint32_t ota = kind == 3 ? 9000 : 123;
            const uint32_t skipped = kind == 2 ? 456 : ota;
            if (kind == 3) {
                seed_active_patch_member(st, 9000, 123);
            }
            rc |= expect_eq("skip seed call",
                            seed_call(st, slot, DSD_SYNC_P25P2_POS,
                                      kind == 1 || kind == 2 ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE,
                                      ota, 123, 456),
                            1);
            for (int blocked = 1; blocked >= 0; --blocked) {
                const double now = dsd_decode_now_mono_s();
                rc |= expect_eq("skip arm current or expired",
                                dsd_tg_policy_call_skip_arm(st, skipped, 456, 0,
                                                            blocked ? now : now - DSD_TG_CALL_SKIP_QUIET_S - 1.0),
                                0);
                int muted = -1, left = -1, right = -1, record = -1;
                rc |= expect_eq("skip mono", dsd_audio_group_gate_mono(opts, st, ota, 0, &muted), 0);
                rc |= expect_eq("skip mono verdict", muted, blocked);
                rc |= expect_eq(
                    "skip dual",
                    dsd_audio_group_gate_dual(opts, st, slot == 0 ? ota : 0, slot == 1 ? ota : 0, 0, 0, &left, &right),
                    0);
                rc |= expect_eq("skip dual verdict", slot == 0 ? left : right, blocked);
                rc |= expect_eq("skip decode verdict", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0), !blocked);
                rc |= expect_eq("skip record", dsd_audio_record_gate_mono(opts, st, &record), 0);
                rc |= expect_eq("skip record verdict", record, !blocked);
            }
        }
    }
    return rc;
}

// Reverse mute (-q) keeps a clear P25 call off the speakers and out of the per-call WAV, on Phase 1 and on each Phase 2
// slot; a decryptable call still plays and records. The verdict is P25's own rule, by the protocol that owns the frame
// (dsd_voice_crypto_audible(), issue #655); the record gate reads what the vocoder stored from it.
static int
test_p25_record_gate_honors_reverse_mute(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (int phase2 = 0; phase2 <= 1; ++phase2) {
        const int synctype = phase2 ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
        for (int slot = 0; slot < (phase2 ? 2 : 1); ++slot) {
            for (int crypto = 0; crypto < 2; ++crypto) {
                for (int reverse = 0; reverse <= 1; ++reverse) {
                    DSD_MEMSET(opts, 0, sizeof(*opts));
                    reset_state(st);
                    opts->reverse_mute = reverse;
                    st->synctype = synctype;
                    st->currentslot = slot;
                    st->p25_crypto_state[slot] = crypto ? DSD_P25_CRYPTO_DECRYPTABLE : DSD_P25_CRYPTO_CLEAR;
                    st->p25_p2_audio_allowed[slot] = 1;
                    st->p2_wacn = 0xBEE00;
                    st->p2_sysid = 0x123;
                    st->p2_cc = 0x456;
                    rc |=
                        expect_eq("p25 record call",
                                  seed_call(st, (uint8_t)slot, synctype, DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456), 1);
                    const int audible = dsd_voice_crypto_audible(opts, st, slot);
                    rc |= expect_eq("p25 verdict", audible, !(reverse && !crypto));
                    st->mbe_slot_muted[slot] = (uint8_t)!audible;
                    int record = -1;
                    rc |= expect_eq("p25 record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
                    rc |= expect_eq(reverse && !crypto ? "reverse mute keeps clear p25 out of the wav"
                                                       : "p25 call records",
                                    record, !(reverse && !crypto));
                }
            }
        }
    }
    return rc;
}

// The P25 rule is for P25 calls (issue #655): YSF full rate borrows the Phase 1 decoder (synctype P25P1) for a YSF
// call that has no P25 crypto state, and is judged as YSF, which classifies no encryption, so -q does not mute it and
// its WAV records; scrambled dPMR borrows the NXDN decoder and is judged by its own scrambling; the P25-only unmute
// override does not reopen a DMR slot the vocoder muted.
static int
test_record_gate_protocol_boundaries(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("ysf reuse call", seed_call(st, 0U, DSD_SYNC_YSF_POS, DSD_CALL_KIND_GROUP_VOICE, 0, 0, 0), 1);
    st->synctype = DSD_SYNC_P25P1_POS;
    opts->reverse_mute = 1;
    rc |= expect_eq("ysf reuse owner", dsd_voice_frame_owner(st), DSD_SYNC_YSF_POS);
    rc |= expect_eq("ysf full rate through the p25 decoder plays", dsd_voice_crypto_audible(opts, st, 0), 1);
    // In a dispatch the frame's protocol decides, whatever the call says.
    st->frame_dispatch_active = 1;
    st->frame_dispatch_synctype = DSD_SYNC_YSF_NEG;
    rc |= expect_eq("ysf dispatch owner", dsd_voice_frame_owner(st), DSD_SYNC_YSF_NEG);
    rc |= expect_eq("ysf dispatched full rate plays", dsd_voice_crypto_audible(opts, st, 0), 1);
    st->frame_dispatch_active = 0;
    int record = -1;
    rc |= expect_eq("ysf reuse record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
    rc |= expect_eq("ysf full rate through the p25 decoder still records", record, 1);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->dmr_mute_encL = 1;
    st->frame_dispatch_active = 1;
    st->frame_dispatch_synctype = DSD_SYNC_DPMR_FS2_POS;
    st->synctype = DSD_SYNC_NXDN_POS;
    st->nxdn_cipher_type = 0x01;
    rc |= expect_eq("scrambled dpmr without key muted", dsd_voice_crypto_audible(opts, st, 0), 0);
    st->R = 1234;
    rc |= expect_eq("scrambled dpmr with key plays", dsd_voice_crypto_audible(opts, st, 0), 1);
    st->R = 0;
    opts->dmr_mute_encL = 0;
    rc |= expect_eq("scrambled dpmr with encrypted audio unmuted plays", dsd_voice_crypto_audible(opts, st, 0), 1);
    opts->dmr_mute_encL = 1;
    st->nxdn_cipher_type = 0;
    st->synctype = DSD_SYNC_DPMR_FS2_POS;
    rc |= expect_eq("clear dpmr half plays", dsd_voice_crypto_audible(opts, st, 0), 1);
    opts->reverse_mute = 1;
    rc |= expect_eq("clear dpmr half muted by -q", dsd_voice_crypto_audible(opts, st, 0), 0);
    st->frame_dispatch_active = 0;

    // SDRTrunk JSON playback admits its own frames: no live P25 classification applies.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_P25P2_POS;
    st->mbe_file_type = 3;
    rc |= expect_eq("json playback plays", dsd_voice_crypto_audible(opts, st, 1), 1);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("dmr muted call",
                    seed_call(st, 0U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456), 1);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    st->mbe_slot_muted[0] = 1;
    opts->dmr_mute_encL = 1;
    opts->unmute_encrypted_p25 = 1;
    record = -1;
    rc |= expect_eq("dmr muted verdict", dsd_voice_crypto_audible(opts, st, 0), 0);
    rc |= expect_eq("dmr muted record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
    rc |= expect_eq("p25 unmute override leaves a muted dmr slot unrecorded", record, 0);
    return rc;
}

// A patched call is judged on the member WG its grant matched, but a user block
// on the over-the-air supergroup itself is final: it mutes the member-matched
// call too (a Lock out whose return to the CC fails leaves the call running).
// An allow-list miss on the supergroup is not a block on it.
static int
test_supergroup_block_mutes_patched_member(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (uint8_t slot = 0; slot < 2; ++slot) {
        for (int block = 0; block < 3; ++block) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            opts->trunk_tune_group_calls = 1;
            st->synctype = DSD_SYNC_P25P2_POS;
            st->currentslot = slot;
            st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
            st->p25_p2_audio_allowed[slot] = 1;
            seed_active_patch_member(st, 9000, 123);
            rc |= expect_eq("sg block member row", seed_policy_group(st, 123U, "A", "MEMBER"), 0);
            if (block == 0) {
                rc |= expect_eq("sg block mode row", seed_policy_group(st, 9000U, "B", "SG"), 0);
            } else if (block == 1) {
                rc |= expect_eq("sg block session avoid", dsd_tg_policy_session_avoid_add(st, 9000U), 0);
            } else {
                opts->trunk_use_allow_list = 1;
            }
            const int blocked = block != 2;
            rc |= expect_eq("sg block seed call",
                            seed_call(st, slot, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9000, 123, 456), 1);
            int muted = -1, left = -1, right = -1, record = -1;
            rc |= expect_eq("sg block mono", dsd_audio_group_gate_mono(opts, st, 9000, 0, &muted), 0);
            rc |= expect_eq("sg block mono verdict", muted, blocked);
            rc |= expect_eq(
                "sg block dual",
                dsd_audio_group_gate_dual(opts, st, slot == 0 ? 9000 : 0, slot == 1 ? 9000 : 0, 0, 0, &left, &right),
                0);
            rc |= expect_eq("sg block dual verdict", slot == 0 ? left : right, blocked);
            rc |= expect_eq("sg block decode verdict", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0), !blocked);
            rc |= expect_eq("sg block record", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq("sg block record verdict", record, !blocked);
        }
    }
    return rc;
}

// A call not published yet is judged as the gate judges a published call of its kind and identities
// (dsd_audio_group_gate_call(), for a decoder choosing between calls before it publishes one): a private call on both
// its parties, a group call on its target, a matching hold passing a mode block, an allow-list miss muting, and the
// mute a caller brings in kept.
static int
test_unpublished_call_gate(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (int private_call = 0; private_call < 2; ++private_call) {
        for (int policy = 0; policy < 6; ++policy) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            st->synctype = DSD_SYNC_TETRA_NDB_POS;
            int want = 0;
            if (policy == 1) {
                rc |= expect_eq("unpublished source block", seed_policy_group(st, 456U, "B", "SOURCE"), 0);
                want = private_call;
            } else if (policy == 2) {
                rc |= expect_eq("unpublished target block", seed_policy_group(st, 123U, "B", "TARGET"), 0);
                want = 1;
            } else if (policy == 3) {
                opts->trunk_use_allow_list = 1;
                rc |= expect_eq("unpublished allow source", seed_policy_group(st, 456U, "A", "SOURCE"), 0);
                want = !private_call;
            } else if (policy == 4) {
                rc |= expect_eq("unpublished held target", seed_policy_group(st, 123U, "B", "TARGET"), 0);
                st->tg_hold = 123U;
                want = 0;
            } else if (policy == 5) {
                rc |= expect_eq("unpublished avoided target", dsd_tg_policy_session_avoid_add(st, 123U), 0);
                want = 1;
            }
            int unpublished = -1;
            rc |= expect_eq("unpublished ret",
                            dsd_audio_group_gate_call(opts, st, private_call, 123U, 456U, 0, &unpublished), 0);
            rc |= expect_eq("unpublished verdict", unpublished, want);
            int kept = -1;
            rc |= expect_eq("unpublished enc ret",
                            dsd_audio_group_gate_call(opts, st, private_call, 123U, 456U, 1, &kept), 0);
            rc |= expect_eq("unpublished enc kept", kept, 1);
            rc |= expect_eq("unpublished seed call",
                            seed_call(st, 0U, DSD_SYNC_TETRA_NDB_POS,
                                      private_call ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE, 123U,
                                      123U, 456U),
                            1);
            int published = -1;
            rc |= expect_eq("published ret", dsd_audio_group_gate_mono(opts, st, 123UL, 0, &published), 0);
            rc |= expect_eq("published verdict matches", published, unpublished);
        }
    }
    int out = 0;
    rc |= expect_eq("unpublished null opts", dsd_audio_group_gate_call(NULL, st, 0, 1U, 2U, 0, &out), -1);
    rc |= expect_eq("unpublished null out", dsd_audio_group_gate_call(opts, st, 0, 1U, 2U, 0, NULL), -1);
    return rc;
}

/* The policy setups test_record_unknown_only_gates() runs, each with --record-unknown-only off and on. */
enum {
    UO_NO_ROW,       /* an unknown talkgroup: records */
    UO_EXACT,        /* a known talkgroup: records only with the rule off */
    UO_RANGE,        /* known through a range row */
    UO_ALIAS,        /* a persisted mode-D alias names a radio, not the talkgroup: unknown */
    UO_HELD,         /* a matching Hold records a known talkgroup past the record block */
    UO_HELD_AVOID,   /* a session avoid still blocks a held talkgroup */
    UO_HELD_SKIP,    /* a call skip still blocks a held talkgroup */
    UO_PRIVATE_SRC,  /* a private call whose source radio is known */
    UO_PRIVATE_NONE, /* a private call between radios without rows */
    UO_CASES
};

/* Seed @p setup for a call on talkgroup 123 from radio 456 on @p slot; returns whether it records with the rule on. */
static int
seed_unknown_only_case(dsd_state* st, uint8_t slot, int setup, int* rc) {
    const int private_call = setup == UO_PRIVATE_SRC || setup == UO_PRIVATE_NONE;
    *rc |= expect_eq("unknown-only call",
                     seed_call(st, slot, st->synctype,
                               private_call ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456),
                     1);
    switch (setup) {
        case UO_EXACT:
        case UO_HELD:
        case UO_HELD_AVOID:
        case UO_HELD_SKIP:
            *rc |= expect_eq("unknown-only exact row", seed_policy_group(st, 123, "A", "Known"), 0);
            break;
        case UO_RANGE: {
            dsd_tg_policy_entry row;
            *rc |= expect_eq("unknown-only range row",
                             dsd_tg_policy_make_exact_entry(100, "A", "Range", DSD_TG_POLICY_SOURCE_IMPORTED, &row), 0);
            row.id_end = 199;
            row.kind = DSD_TG_POLICY_ROW_RANGE;
            *rc |= expect_eq("unknown-only range add", dsd_tg_policy_add_range_entry(st, &row), 0);
            break;
        }
        case UO_ALIAS: *rc |= expect_eq("unknown-only alias row", seed_policy_group(st, 123, "D", "Alias"), 0); break;
        case UO_PRIVATE_SRC:
            *rc |= expect_eq("unknown-only radio row", seed_policy_group(st, 456, "A", "Known radio"), 0);
            break;
        default: break;
    }
    if (setup == UO_HELD || setup == UO_HELD_AVOID || setup == UO_HELD_SKIP) {
        st->tg_hold = 123;
    }
    if (setup == UO_HELD_AVOID) {
        *rc |= expect_eq("unknown-only avoid", dsd_tg_policy_session_avoid_add(st, 123), 0);
    }
    if (setup == UO_HELD_SKIP) {
        *rc |= expect_eq("unknown-only skip", dsd_tg_policy_call_skip_arm(st, 123, 456, 0, dsd_decode_now_mono_s()), 0);
    }
    switch (setup) {
        case UO_NO_ROW:
        case UO_ALIAS:
        case UO_HELD:
        case UO_PRIVATE_NONE: return 1;
        default: return 0;
    }
}

// Record only unknown talkgroups (issue #708) through the record gates every per-call recording reads, on each
// protocol and slot: a known call records as if its row said record=off, and nothing else moves (it still plays).
static int
test_record_unknown_only_gates(dsd_opts* opts, dsd_state* st) {
    static const struct {
        int synctype;
        uint8_t slots;
    } protocols[] = {
        {DSD_SYNC_P25P1_POS, 1}, {DSD_SYNC_P25P2_POS, 2}, {DSD_SYNC_DMR_BS_VOICE_POS, 2}, {DSD_SYNC_NXDN_POS, 1}};

    int rc = 0;
    for (size_t p = 0; p < sizeof protocols / sizeof protocols[0]; ++p) {
        for (uint8_t slot = 0; slot < protocols[p].slots; ++slot) {
            for (int setup = 0; setup < UO_CASES; ++setup) {
                for (int unknown_only = 0; unknown_only <= 1; ++unknown_only) {
                    DSD_MEMSET(opts, 0, sizeof(*opts));
                    reset_state(st);
                    opts->trunk_tune_group_calls = opts->trunk_tune_private_calls = 1;
                    opts->record_unknown_only = unknown_only;
                    st->synctype = protocols[p].synctype;
                    st->currentslot = slot;
                    st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
                    st->p25_p2_audio_allowed[slot] = 1;
                    const int records_with_rule = seed_unknown_only_case(st, slot, setup, &rc);
                    const int blocked_anyway = setup == UO_HELD_AVOID || setup == UO_HELD_SKIP;
                    const int want = blocked_anyway ? 0 : (unknown_only ? records_with_rule : 1);
                    int record = -1;
                    int allow = -1;
                    int muted = -1;
                    rc |= expect_eq("unknown-only mono record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
                    rc |= expect_eq("unknown-only slot record gate",
                                    dsd_audio_record_policy_gate_slot(opts, st, slot, &allow), 0);
                    rc |=
                        expect_eq("unknown-only playback gate", dsd_audio_group_gate_mono(opts, st, 123, 0, &muted), 0);
                    if (record != want || allow != want || muted != blocked_anyway) {
                        DSD_FPRINTF(stderr,
                                    "unknown-only synctype %d slot %u setup %d rule %d: record %d slot %d muted %d, "
                                    "want record %d muted %d\n",
                                    protocols[p].synctype, slot, setup, unknown_only, record, allow, muted, want,
                                    blocked_anyway);
                        rc = 1;
                    }
                }
            }
        }
    }
    return rc;
}

/* D6: a Hold overrides the talkgroup part only. A held blocked talkgroup whose radio is record-off plays and is not
 * recorded; whose radio is blocked stays muted. Group and private calls, P25 Phase 1 (mono) and both Phase 2 slots
 * (mixers, record gate, decode gate and the playout verdict). */
static int
test_hold_keeps_radio_restrictions(dsd_opts* opts, dsd_state* st) {
    int rc = 0;

    const struct {
        const char* mode;
        int audio, record;
        int plays, records;
    } radio[] = {{NULL, 1, 1, 1, 1}, {"A", 1, 0, 1, 0}, {"A", 0, 0, 0, 0}, {"B", 0, 0, 0, 0}};

    for (int phase2 = 0; phase2 <= 1; ++phase2) {
        for (int slot = 0; slot < (phase2 ? 2 : 1); ++slot) {
            for (int private_call = 0; private_call <= 1; ++private_call) {
                for (size_t r = 0; r < sizeof radio / sizeof radio[0]; ++r) {
                    DSD_MEMSET(opts, 0, sizeof(*opts));
                    reset_state(st);
                    const int synctype = phase2 ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
                    st->synctype = synctype;
                    st->currentslot = slot;
                    st->tg_hold = 123;
                    st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
                    st->p25_p2_audio_allowed[slot] = 1;
                    rc |= expect_eq("hold-radio blocked talkgroup", seed_policy_group(st, 123, "B", "Held"), 0);
                    if (radio[r].mode) {
                        rc |= expect_eq("hold-radio row",
                                        dsd_test_install_radio_policy(st, 456, radio[r].mode, radio[r].audio,
                                                                      radio[r].record, radio[r].audio),
                                        0);
                    }
                    rc |= expect_eq("hold-radio call",
                                    seed_call(st, slot, synctype,
                                              private_call ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE,
                                              123, 123, 456),
                                    1);
                    int muted = -1;
                    int record = -1;
                    rc |= expect_eq("hold-radio mono", dsd_audio_group_gate_mono(opts, st, 123, 0, &muted), 0);
                    rc |= expect_eq("hold-radio mono verdict", muted, !radio[r].plays);
                    rc |= expect_eq("hold-radio record", dsd_audio_record_gate_mono(opts, st, &record), 0);
                    rc |= expect_eq("hold-radio record verdict", record, radio[r].records);
                    rc |= expect_eq("hold-radio record slot",
                                    dsd_audio_record_policy_gate_slot(opts, st, slot, &record), 0);
                    rc |= expect_eq("hold-radio record slot verdict", record, radio[r].records);
                    if (phase2) {
                        int left = -1;
                        int right = -1;
                        rc |= expect_eq("hold-radio dual",
                                        dsd_audio_group_gate_dual(opts, st, slot == 0 ? 123 : 0, slot == 1 ? 123 : 0, 0,
                                                                  0, &left, &right),
                                        0);
                        rc |= expect_eq("hold-radio dual verdict", slot == 0 ? left : right, !radio[r].plays);
                        rc |= expect_eq("hold-radio decode", dsd_p25p2_decode_audio_allowed(opts, st, slot, 0),
                                        radio[r].plays);
                        dsd_p25p2_playout_verdict verdict;
                        rc |= expect_eq("hold-radio playout verdict",
                                        dsd_p25p2_playout_policy_verdict(opts, st, slot, &verdict, NULL, NULL), 1);
                        rc |= expect_eq("hold-radio playout hold", verdict.hold, radio[r].plays);
                        rc |= expect_eq("hold-radio playout blocked", verdict.blocked, !radio[r].plays);
                        rc |= expect_eq("hold-radio playout recordable", verdict.recordable, radio[r].records);
                    }
                }
            }
        }
    }
    return rc;
}

// A patched P25 call records on the policy target (the member WG its grant matched), not the over-the-air supergroup:
// the rule follows the record decision, so a listed supergroup alone leaves the member call unknown.
static int
test_record_unknown_only_p25_policy_target(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (uint8_t slot = 0; slot < 2; ++slot) {
        for (int listed = 0; listed < 2; ++listed) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            opts->trunk_tune_group_calls = 1;
            opts->record_unknown_only = 1;
            st->synctype = DSD_SYNC_P25P2_POS;
            st->currentslot = slot;
            st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
            st->p25_p2_audio_allowed[slot] = 1;
            seed_active_patch_member(st, 9000, 123);
            rc |= expect_eq("unknown-only patch row",
                            seed_policy_group(st, listed ? 123U : 9000U, "A", listed ? "Member" : "Supergroup"), 0);
            rc |= expect_eq("unknown-only patch call",
                            seed_call(st, slot, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9000, 123, 456), 1);
            int record = -1;
            rc |= expect_eq("unknown-only patch record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq(listed ? "a listed member is known" : "a listed supergroup leaves the member unknown",
                            record, !listed);
            int muted = -1;
            rc |= expect_eq("unknown-only patch playback", dsd_audio_group_gate_mono(opts, st, 9000, 0, &muted), 0);
            rc |= expect_eq("the patched call still plays", muted, 0);
        }
    }
    return rc;
}

// The P25 unmute override (and reverse mute) admit undeciphered audio to playback and recording; the unknown-only rule
// still keeps a known talkgroup's call out of the recording, and an unknown one records as the override admits it.
static int
test_record_unknown_only_p25_unmute(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (int phase2 = 0; phase2 <= 1; ++phase2) {
        const int synctype = phase2 ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
        for (int reverse = 0; reverse <= 1; ++reverse) {
            for (int listed = 0; listed <= 1; ++listed) {
                DSD_MEMSET(opts, 0, sizeof(*opts));
                reset_state(st);
                opts->trunk_tune_enc_calls = 1;
                opts->unmute_encrypted_p25 = reverse ? 0 : 1;
                opts->reverse_mute = reverse;
                opts->record_unknown_only = 1;
                st->synctype = synctype;
                st->currentslot = 0;
                st->p25_crypto_state[0] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
                st->p25_p2_audio_allowed[0] = 1;
                if (listed) {
                    rc |= expect_eq("unmute row", seed_policy_group(st, 123U, "A", "Known"), 0);
                }
                rc |=
                    expect_eq("unmute call", seed_call(st, 0U, synctype, DSD_CALL_KIND_GROUP_VOICE, 123, 123, 456), 1);
                const int audible = dsd_voice_crypto_audible(opts, st, 0);
                rc |= expect_eq("the override admits the undeciphered call", audible, 1);
                st->mbe_slot_muted[0] = (uint8_t)!audible;
                int record = -1;
                rc |= expect_eq("unmute record gate", dsd_audio_record_gate_mono(opts, st, &record), 0);
                rc |= expect_eq(listed ? "a known talkgroup stays unrecorded under the override"
                                       : "an unknown talkgroup records under the override",
                                record, !listed);
            }
        }
    }
    return rc;
}

/* D5: a call tuned while its source was unknown is muted and stops recording once the source decodes as a blocked
 * radio; the gates never end the call (no mid-call release for a radio rule). */
static int
test_midcall_source_mute(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (int phase2 = 0; phase2 <= 1; ++phase2) {
        for (int blocked = 0; blocked <= 1; ++blocked) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            const int synctype = phase2 ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
            st->synctype = synctype;
            st->currentslot = 0;
            st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
            st->p25_p2_audio_allowed[0] = 1;
            rc |= expect_eq("midcall radio row",
                            blocked ? dsd_test_install_radio_policy(st, 777, "B", 0, 0, 0)
                                    : dsd_test_install_radio_policy(st, 777, "A", 1, 0, 1),
                            0);
            dsd_call_observation observation = {
                .protocol = synctype,
                .slot = 0,
                .kind = DSD_CALL_KIND_GROUP_VOICE,
                .ota_target_id = 300,
                .policy_target_id = 300,
                .ota_source_id = 0,
                .observed_m = 1.0,
            };
            rc |= expect_eq("midcall tuned without a source",
                            dsd_call_state_observe(st, &observation, DSD_CALL_BOUNDARY_BEGIN), 1);
            int muted = -1;
            int record = -1;
            rc |= expect_eq("midcall unknown plays", dsd_audio_group_gate_mono(opts, st, 300, 0, &muted), 0);
            rc |= expect_eq("midcall unknown plays verdict", muted, 0);
            rc |= expect_eq("midcall unknown records", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq("midcall unknown records verdict", record, 1);
            observation.ota_source_id = 777;
            observation.observed_m = 2.0;
            (void)dsd_call_state_observe(st, &observation, DSD_CALL_BOUNDARY_CONTINUE);
            rc |= expect_eq("midcall learned", dsd_audio_group_gate_mono(opts, st, 300, 0, &muted), 0);
            rc |= expect_eq("midcall learned mute", muted, blocked);
            rc |= expect_eq("midcall learned record", dsd_audio_record_gate_mono(opts, st, &record), 0);
            rc |= expect_eq("midcall learned record verdict", record, 0);
            if (phase2) {
                rc |= expect_eq("midcall learned decode", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), !blocked);
            }
            dsd_call_snapshot call;
            rc |= expect_eq("midcall call kept",
                            dsd_call_state_get(st, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                                && call.ota_source_id == 777U,
                            1);
        }
    }
    return rc;
}

/* Issue #1036, D6: a conventional P25 call whose source is checked as the literal 0 mid-call is judged from then on by
 * the radio list's exact `0` row, as a radio learned mid-call is by its row: before the mark it plays and records as
 * unknown; after it, B or DE and audio=off mute it and stop its recording, record=off stops the recording only and
 * stream=off keeps it out of the export only (CORE_WAV_JOURNAL judges the export). Group and private calls,
 * under a Hold, on a patch (the stored member kept, or one the resolver selects for a call stored on the supergroup),
 * and a Phase 2 frame still reading the marked call; the record gate's policy half, which the static WAV and the MBE
 * capture ask, agrees. An unchecked 0 stays unknown. */
static int
test_midcall_checked_zero_source(dsd_opts* opts, dsd_state* st) {
    static const struct {
        const char* row; /* mode,audio,record,stream */
        int plays, records;
    } rows[] = {
        {"B,,,", 0, 0}, {"DE,,,", 0, 0}, {"A,off,,", 0, 0}, {"A,on,off,on", 1, 0}, {"A,on,on,off", 1, 1},
    };

    enum { PLAIN_GROUP, PRIVATE_CALL, HELD_GROUP, PATCH_KEPT, PATCH_SELECTED, UNCHECKED, SCENARIOS };

    static const char* const names[SCENARIOS] = {"group",      "private",        "held",
                                                 "patch kept", "patch selected", "unchecked"};
    int rc = 0;
    for (size_t r = 0; r < sizeof rows / sizeof rows[0]; r++) {
        for (int sc = 0; sc < SCENARIOS; sc++) {
            char tag[128];
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            opts->trunk_tune_group_calls = 1;
            opts->trunk_tune_private_calls = 1;
            st->synctype = DSD_SYNC_P25P1_POS;
            st->currentslot = 0;
            st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
            st->p25_p2_audio_allowed[0] = 1;
            char csv[128];
            DSD_SNPRINTF(csv, sizeof csv, "id,name,mode,audio,record,stream\n0,Zero,%s\n42,Control,B,,,\n",
                         rows[r].row);
            rc |= expect_eq("checked zero list", dsd_test_install_radio_csv(st, csv), 0);
            rc |= expect_eq("checked zero list loaded", dsd_tg_policy_radio_blocked(st, 42), 1);
            uint64_t ota = 300U;
            uint64_t stored = 300U;
            const int patched = sc == PATCH_KEPT || sc == PATCH_SELECTED;
            if (patched) {
                /* Under the allow list with only member 22 listed, the unlisted supergroup cannot play on its own
                   decision: a call stored on it is judged on the member the resolver selects. */
                opts->trunk_use_allow_list = 1;
                seed_active_patch_member(st, 500, 22);
                rc |= expect_eq("checked zero member row", seed_policy_group(st, 22U, "A", "MEMBER"), 0);
                ota = 500U;
                stored = sc == PATCH_KEPT ? 22U : 500U;
            }
            if (sc == HELD_GROUP) {
                st->tg_hold = 300U;
            }
            dsd_call_observation observation = {
                .protocol = DSD_SYNC_P25P1_POS,
                .slot = 0,
                .kind = sc == PRIVATE_CALL ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE,
                .ota_target_id = ota,
                .policy_target_id = stored,
                .observed_m = 1.0,
            };
            rc |= expect_eq("checked zero opens", dsd_call_state_observe(st, &observation, DSD_CALL_BOUNDARY_BEGIN), 1);
            int muted = -1;
            int record = -1;
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: before the mark plays", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_audio_group_gate_mono(opts, st, (unsigned long)ota, 0, &muted) == 0 && muted == 0,
                            1);
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: before the mark records", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_audio_record_gate_mono(opts, st, &record) == 0 && record == 1, 1);

            observation.source_zero_checked = sc == UNCHECKED ? 0U : 1U;
            observation.observed_m = 2.0;
            rc |= expect_eq("checked zero continues",
                            dsd_call_state_observe(st, &observation, DSD_CALL_BOUNDARY_CONTINUE), 0);
            const int checked = sc != UNCHECKED;
            const int plays = checked ? rows[r].plays : 1;
            const int records = checked ? rows[r].records : 1;
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: audio", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_audio_group_gate_mono(opts, st, (unsigned long)ota, 0, &muted) == 0 ? !muted : -1,
                            plays);
            int left = -1;
            int right = -1;
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: dual audio", names[sc], rows[r].row);
            rc |= expect_eq(
                tag, dsd_audio_group_gate_dual(opts, st, (unsigned long)ota, 0, 0, 0, &left, &right) == 0 ? !left : -1,
                plays);
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: record", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_audio_record_gate_mono(opts, st, &record) == 0 ? record : -1, records);
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: static WAV and MBE capture", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_audio_record_policy_gate_slot(opts, st, 0, &record) == 0 ? record : -1, records);
            DSD_SNPRINTF(tag, sizeof tag, "%s %s: a Phase 2 frame judges the marked call", names[sc], rows[r].row);
            rc |= expect_eq(tag, dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), plays);
            if (patched) {
                uint64_t epoch = 0;
                dsd_p25p2_policy_key key;
                DSD_SNPRINTF(tag, sizeof tag, "%s %s: judged on member 22", names[sc], rows[r].row);
                rc |= expect_eq(
                    tag, dsd_p25p2_playout_policy_key(opts, st, 0, &epoch, &key) == 1 ? (int)key.policy_target : -1,
                    22);
            }
        }
    }
    return rc;
}

/* The scenarios of test_patch_media_keep_or_resolve(). */
typedef enum {
    PATCH_MEDIA_LONG_DWELL = 0,
    PATCH_MEDIA_MEMBER_DELETED,
    PATCH_MEDIA_GROUP_TUNING_OFF,
    PATCH_MEDIA_DECRYPTABLE,
    PATCH_MEDIA_CATCH_ALL_MEMBER,
    PATCH_MEDIA_CATCH_ALL_SG,
    PATCH_MEDIA_LOCKED_SG,
    PATCH_MEDIA_LOCKED_MEMBER,
    PATCH_MEDIA_EXPLICIT_SG_BLOCK,
    PATCH_MEDIA_HOLD_MEMBER_SG_BLOCK,
    PATCH_MEDIA_HOLD_MEMBER_SG_BLOCK_STORED_SG,
    PATCH_MEDIA_HOLD_MEMBER_SG_SKIP,
    PATCH_MEDIA_HOLD_MEMBER_SG_AVOID,
    PATCH_MEDIA_STORED_SG_KEPT,
    PATCH_MEDIA_COUNT,
} patch_media_case;

static const char* const k_patch_media_names[PATCH_MEDIA_COUNT] = {
    "long voice-channel dwell (preservation)",
    "chosen member deleted, another listened member",
    "group tuning off, routed audio",
    "decryptable encrypted call",
    "catch-all B, stored member",
    "catch-all B, stored supergroup",
    "retained SG lockout, unlisted SG, stored supergroup",
    "retained SG lockout, unlisted SG, stored member (preservation)",
    "explicit SG row B (preservation)",
    "held member, explicit SG row B (base behaviour)",
    "held member, explicit SG row B, stored supergroup",
    "held member, SG call skip",
    "held member, SG session avoid",
    "listened supergroup kept over a higher-priority member",
};

/* Whether scenario @p c plays. */
static int
patch_media_audible(patch_media_case c) {
    return c != PATCH_MEDIA_EXPLICIT_SG_BLOCK && c != PATCH_MEDIA_HOLD_MEMBER_SG_SKIP
           && c != PATCH_MEDIA_HOLD_MEMBER_SG_AVOID;
}

/* A live patch 9700 = {9701, 9702} on the listening clock; @p count members. */
static void
seed_patch_members(dsd_state* st, int count) {
    st->p25_patch_count = 1;
    st->p25_patch_sgid[0] = 9700U;
    st->p25_patch_is_patch[0] = 1U;
    st->p25_patch_active[0] = 1U;
    st->p25_patch_wgid_count[0] = (uint8_t)count;
    st->p25_patch_wgid[0][0] = 9701U;
    st->p25_patch_wgid[0][1] = 9702U;
    dsd_p25_patch_touch_members(st, 0);
}

/* Configure scenario @p c; returns the stored policy target of the call. */
static uint32_t
patch_media_setup(dsd_opts* opts, dsd_state* st, patch_media_case c, int slot, int* rc) {
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_use_allow_list = 1;
    seed_patch_members(st, 2);
    *rc |= expect_eq("patch media member row", seed_policy_group(st, 9701U, "A", "MEMBER"), 0);
    switch (c) {
        case PATCH_MEDIA_LONG_DWELL: return 9701U;
        case PATCH_MEDIA_MEMBER_DELETED:
            *rc |= expect_eq("patch media second member row", seed_policy_group(st, 9702U, "A", "MEMBER-2"), 0);
            return 9701U;
        case PATCH_MEDIA_GROUP_TUNING_OFF: opts->trunk_tune_group_calls = 0; return 9700U;
        case PATCH_MEDIA_DECRYPTABLE:
            opts->trunk_tune_enc_calls = 0;
            st->p25_crypto_state[slot] = DSD_P25_CRYPTO_DECRYPTABLE;
            st->payload_algid = 0x84;
            st->payload_algidR = 0x84;
            return 9700U;
        case PATCH_MEDIA_CATCH_ALL_MEMBER:
        case PATCH_MEDIA_CATCH_ALL_SG: {
            opts->trunk_use_allow_list = 0;
            dsd_tg_policy_entry e;
            DSD_MEMSET(&e, 0, sizeof(e));
            e.kind = DSD_TG_POLICY_ROW_PATTERN;
            DSD_SNPRINTF(e.pattern, sizeof(e.pattern), "%s", "*");
            DSD_SNPRINTF(e.mode, sizeof(e.mode), "%s", "B");
            e.source = DSD_TG_POLICY_SOURCE_IMPORTED;
            *rc |= expect_eq("patch media catch-all", dsd_tg_policy_add_pattern_entry(st, &e), 0);
            return c == PATCH_MEDIA_CATCH_ALL_MEMBER ? 9701U : 9700U;
        }
        case PATCH_MEDIA_LOCKED_SG:
        case PATCH_MEDIA_LOCKED_MEMBER:
            opts->trunk_tune_enc_calls = 0;
            (void)dsd_enc_lockout_note(st, 9700U, 1, 0x84, 4);
            *rc |= expect_eq("patch media lockout armed", dsd_enc_lockout_is_blocked(opts, st, 9700U, 1), 1);
            return c == PATCH_MEDIA_LOCKED_SG ? 9700U : 9701U;
        case PATCH_MEDIA_EXPLICIT_SG_BLOCK:
            *rc |= expect_eq("patch media SG row", seed_policy_group(st, 9700U, "B", "SG"), 0);
            return 9701U;
        case PATCH_MEDIA_HOLD_MEMBER_SG_BLOCK:
        case PATCH_MEDIA_HOLD_MEMBER_SG_BLOCK_STORED_SG:
            st->tg_hold = 9701U;
            *rc |= expect_eq("patch media held SG row", seed_policy_group(st, 9700U, "B", "SG"), 0);
            return c == PATCH_MEDIA_HOLD_MEMBER_SG_BLOCK ? 9701U : 9700U;
        case PATCH_MEDIA_HOLD_MEMBER_SG_SKIP:
            st->tg_hold = 9701U;
            *rc |= expect_eq("patch media SG skip",
                             dsd_tg_policy_call_skip_arm(st, 9700U, 4567U, 0, dsd_decode_now_mono_s()), 0);
            return 9701U;
        case PATCH_MEDIA_HOLD_MEMBER_SG_AVOID:
            st->tg_hold = 9701U;
            *rc |= expect_eq("patch media SG avoid", dsd_tg_policy_session_avoid_add(st, 9700U), 0);
            return 9701U;
        case PATCH_MEDIA_STORED_SG_KEPT: {
            opts->trunk_use_allow_list = 0;
            dsd_tg_policy_entry high;
            *rc |=
                expect_eq("patch media high-priority member",
                          dsd_tg_policy_make_exact_entry(9702U, "A", "HIGH", DSD_TG_POLICY_SOURCE_IMPORTED, &high), 0);
            high.priority = 50;
            *rc |= expect_eq("patch media high-priority row", dsd_tg_policy_append_exact(st, &high), 0);
            return 9700U;
        }
        case PATCH_MEDIA_COUNT:
        default: break;
    }
    return 9700U;
}

/* What happens to the call after it started: time passes or the chosen member leaves the patch. */
static void
patch_media_after_start(dsd_state* st, patch_media_case c, uint64_t* now_ns) {
    if (c == PATCH_MEDIA_LONG_DWELL) {
        *now_ns += 60ULL * 1000000000ULL;
        dsd_decode_clock_test_set_ns(*now_ns);
    } else if (c == PATCH_MEDIA_MEMBER_DELETED) {
        st->p25_patch_wgid[0][0] = 9702U;
        st->p25_patch_wgid_count[0] = 1U;
    }
}

static int
patch_media_expect(const char* name, const dsd_opts* opts, const dsd_state* st, int phase2, int slot, int audible) {
    int rc = 0;
    int muted = -1;
    int record = -1;
    char tag[160];
    DSD_SNPRINTF(tag, sizeof tag, "%s P%d slot %d", name, phase2 ? 2 : 1, slot);
    rc |= expect_eq(tag, dsd_audio_group_gate_mono(opts, st, 9700, 0, &muted), 0);
    rc |= expect_eq(tag, muted, !audible);
    rc |= expect_eq(tag, dsd_audio_record_policy_gate_slot(opts, st, slot, &record), 0);
    rc |= expect_eq(tag, record, audible);
    if (phase2) {
        int left = -1;
        int right = -1;
        rc |= expect_eq(
            tag, dsd_audio_group_gate_dual(opts, st, slot == 0 ? 9700 : 0, slot == 1 ? 9700 : 0, 0, 0, &left, &right),
            0);
        rc |= expect_eq(tag, slot == 0 ? left : right, !audible);
        rc |= expect_eq(tag, dsd_p25p2_decode_audio_allowed(opts, st, slot, 0x84), audible);
        dsd_p25p2_playout_verdict verdict;
        rc |= expect_eq(tag, dsd_p25p2_playout_policy_verdict(opts, st, slot, &verdict, NULL, NULL), 1);
        rc |= expect_eq(tag, verdict.blocked, !audible);
        rc |= expect_eq(tag, verdict.recordable, audible);
    }
    if (rc) {
        DSD_FPRINTF(stderr, "patch media case failed: %s\n", tag);
    }
    return rc;
}

/* Patched P25 media keep-or-resolve: the stored policy target is kept while it is a current member that may play,
   otherwise the patch resolver (media) answers, on Phase 1 and both Phase 2 slots. */
static int
test_patch_media_keep_or_resolve(dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    for (int c = 0; c < PATCH_MEDIA_COUNT; ++c) {
        for (int phase2 = 0; phase2 <= 1; ++phase2) {
            for (int slot = 0; slot < (phase2 ? 2 : 1); ++slot) {
                uint64_t now_ns = 5000000000000ULL;
                dsd_decode_clock_use_test(now_ns);
                DSD_MEMSET(opts, 0, sizeof(*opts));
                reset_state(st);
                const int synctype = phase2 ? DSD_SYNC_P25P2_POS : DSD_SYNC_P25P1_POS;
                st->synctype = synctype;
                st->currentslot = slot;
                st->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
                st->p25_p2_audio_allowed[slot] = 1;
                const uint32_t stored = patch_media_setup(opts, st, (patch_media_case)c, slot, &rc);
                rc |=
                    expect_eq("patch media call",
                              seed_call(st, (uint8_t)slot, synctype, DSD_CALL_KIND_GROUP_VOICE, 9700, stored, 4567), 1);
                patch_media_after_start(st, (patch_media_case)c, &now_ns);
                const int audible = patch_media_audible((patch_media_case)c);
                rc |= patch_media_expect(k_patch_media_names[c], opts, st, phase2, slot, audible);
                if (phase2 && c == PATCH_MEDIA_STORED_SG_KEPT) {
                    // A listened supergroup is kept as stored: the verdict key does not move to the member.
                    dsd_p25p2_policy_key key;
                    rc |= expect_eq("stored SG kept key", dsd_p25p2_playout_policy_key(opts, st, slot, NULL, &key), 1);
                    rc |= expect_eq("stored SG kept target", (int)key.policy_target, 9700);
                }
                dsd_decode_clock_use_system();
            }
        }
    }
    return rc;
}

/* An NXDN Type-C group call from radio 1001 to talkgroup 2002, which has no row: whether it is followed (the policy
 * NXDN's grant and held-call paths use) beside whether it plays, for each Hold, -W and row for the radio's number.
 * Nothing is followed to be muted (issue #1008). */
static int
test_type_c_follow_agrees_with_gate(dsd_opts* opts, dsd_state* st) {
    static const struct {
        uint32_t hold;
        int allow_list;
        int tune;
        int muted;
    } cases[] = {
        {0U, 0, 1, 0},    {0U, 1, 0, 1},    {1001U, 0, 0, 1}, {1001U, 1, 0, 1},
        {2002U, 0, 1, 0}, {2002U, 1, 0, 0}, {3003U, 0, 0, 1}, {3003U, 1, 0, 1},
    };

    static const struct {
        const char* name;
        uint32_t first;
        uint32_t last;
        const char* mode;
        int refuses;
    } rows[] = {
        {"no row", 0U, 0U, NULL, 0},           {"radio A", 1001U, 1001U, "A", 0}, {"radio B", 1001U, 1001U, "B", 1},
        {"radio DE", 1001U, 1001U, "DE", 1},   {"range A", 1000U, 1999U, "A", 0}, {"range B", 1000U, 1999U, "B", 0},
        {"another row", 4004U, 4004U, "A", 0},
    };

    int rc = 0;
    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            reset_state(st);
            opts->trunk_enable = 1;
            opts->trunk_tune_group_calls = 1;
            opts->trunk_use_allow_list = cases[c].allow_list;
            st->tg_hold = cases[c].hold;
            st->synctype = st->lastsynctype = DSD_SYNC_NXDN_POS;
            if (rows[r].mode) {
                dsd_tg_policy_entry row;
                rc |= expect_eq("type-c row made",
                                dsd_tg_policy_make_exact_entry(rows[r].first, rows[r].mode, "Row",
                                                               DSD_TG_POLICY_SOURCE_IMPORTED, &row),
                                0);
                row.id_end = rows[r].last;
                row.kind = rows[r].first == rows[r].last ? DSD_TG_POLICY_ROW_EXACT : DSD_TG_POLICY_ROW_RANGE;
                rc |= expect_eq("type-c row added",
                                row.kind == DSD_TG_POLICY_ROW_EXACT ? dsd_tg_policy_append_exact(st, &row)
                                                                    : dsd_tg_policy_add_range_entry(st, &row),
                                0);
            }
            rc |= expect_eq("type-c call",
                            seed_call(st, 0U, DSD_SYNC_NXDN_POS, DSD_CALL_KIND_GROUP_VOICE, 2002U, 2002U, 1001U), 1);
            dsd_tg_policy_decision decision;
            int muted = -1;
            rc |= expect_eq("type-c judged",
                            dsd_tg_policy_evaluate_group_source_fallback(opts, st, 2002U, 1001U, 0, 0, &decision), 0);
            rc |= expect_eq("type-c gate", dsd_audio_group_gate_mono(opts, st, 2002U, 0, &muted), 0);
            const int tune = cases[c].tune && !rows[r].refuses;
            if (decision.tune_allowed != tune || muted != cases[c].muted) {
                DSD_FPRINTF(stderr, "FAIL: type-c %s hold=%u -W=%d: tune %d want %d, muted %d want %d\n", rows[r].name,
                            cases[c].hold, cases[c].allow_list, decision.tune_allowed, tune, muted, cases[c].muted);
                rc = 1;
            }
        }
    }
    return rc;
}

int
main(void) {
    int rc = 0;

    // dsd_opts is sizeable enough to keep off the function stack in tests.
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        DSD_FPRINTF(stderr, "alloc-failed: dsd_opts\n");
        return 1;
    }

    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        DSD_FPRINTF(stderr, "alloc-failed: dsd_state\n");
        free(opts);
        return 1;
    }

    // Case 1: Explicit block list on slot R while slot L remains allowed.
    rc |= expect_eq("case1-seed-a", seed_policy_group(st, 100U, "A", "ALLOW"), 0);
    rc |= expect_eq("case1-seed-b", seed_policy_group(st, 200U, "B", "BLOCK"), 0);
    {
        int outL = -1, outR = -1;
        rc |= expect_eq("case1-ret", dsd_audio_group_gate_dual(opts, st, 100UL, 200UL, 0, 0, &outL, &outR), 0);
        rc |= expect_eq("case1-outL", outL, 0);
        rc |= expect_eq("case1-outR", outR, 1);
    }

    // Case 2: Allow-list mode defaults unknown TGs to blocked.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case2-seed-a", seed_policy_group(st, 300U, "A", "ONLY"), 0);
    {
        int outL = -1, outR = -1;
        rc |= expect_eq("case2-ret", dsd_audio_group_gate_dual(opts, st, 300UL, 301UL, 0, 0, &outL, &outR), 0);
        rc |= expect_eq("case2-outL", outL, 0);
        rc |= expect_eq("case2-outR", outR, 1);
    }

    // Case 2b: "DE" lockout mode should be treated as blocked by audio gate.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("case2b-seed-a", seed_policy_group(st, 310U, "DE", "ENC-LOCKOUT"), 0);
    {
        int outL = -1;
        rc |= expect_eq("case2b-ret", dsd_audio_group_gate_mono(opts, st, 310UL, 0, &outL), 0);
        rc |= expect_eq("case2b-outL", outL, 1);
    }

    // Case 2c: Explicit audio=off policy blocks audio.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("case2c-append", append_policy_group(st, 311U, "A", "AUDIO-OFF", 0, 1, 1), 0);
    {
        int outL = -1;
        rc |= expect_eq("case2c-ret", dsd_audio_group_gate_mono(opts, st, 311UL, 0, &outL), 0);
        rc |= expect_eq("case2c-outL", outL, 1);
    }

    // Case 2d: Disabling group-call tuning does not mute already-routed audio.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_tune_group_calls = 0;
    rc |= expect_eq("case2d-seed-a", seed_policy_group(st, 312U, "A", "GROUP-DISABLED"), 0);
    {
        int outL = -1;
        rc |= expect_eq("case2d-ret", dsd_audio_group_gate_mono(opts, st, 312UL, 0, &outL), 0);
        rc |= expect_eq("case2d-outL", outL, 0);
    }

    // Case 2e: Disabling data-call tuning does not mute already-routed audio.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_tune_data_calls = 0;
    rc |= expect_eq("case2e-seed-a", seed_policy_group(st, 313U, "A", "DATA-DISABLED"), 0);
    {
        int outL = -1;
        rc |= expect_eq("case2e-ret", dsd_audio_group_gate_mono(opts, st, 313UL, 0, &outL), 0);
        rc |= expect_eq("case2e-outL", outL, 0);
    }

    // Case 3: TG hold mutes non-matching slot and force-unmutes matching slot.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("case3-seed-a", seed_policy_group(st, 400U, "A", "LEFT"), 0);
    rc |= expect_eq("case3-seed-b", seed_policy_group(st, 401U, "B", "RIGHT-BLOCKED"), 0);
    st->tg_hold = 401U;
    {
        int outL = -1, outR = -1;
        rc |= expect_eq("case3-ret", dsd_audio_group_gate_dual(opts, st, 400UL, 401UL, 0, 0, &outL, &outR), 0);
        rc |= expect_eq("case3-outL", outL, 1);
        rc |= expect_eq("case3-outR", outR, 0);
    }

    // Case 3b: Encrypted baseline stays muted, held or not: a hold decides the talkgroup policy, never encryption
    // (issue #655), as P25 and the record gate already had it.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("case3b-seed-a", seed_policy_group(st, 410U, "A", "BASELINE"), 0);
    {
        int outL = -1;
        rc |= expect_eq("case3b-ret-a", dsd_audio_group_gate_mono(opts, st, 410UL, 1, &outL), 0);
        rc |= expect_eq("case3b-out-a", outL, 1);
        st->tg_hold = 410U;
        rc |= expect_eq("case3b-ret-b", dsd_audio_group_gate_mono(opts, st, 410UL, 1, &outL), 0);
        rc |= expect_eq("case3b-out-b", outL, 1);
        int outR = -1;
        rc |= expect_eq("case3b-ret-c", dsd_audio_group_gate_dual(opts, st, 410UL, 410UL, 1, 0, &outL, &outR), 0);
        rc |= expect_eq("case3b-out-c-left", outL, 1);
        rc |= expect_eq("case3b-out-c-right", outR, 0);
    }

    // Defensive API contract checks.
    {
        int out = 0;
        rc |= expect_eq("null-mono", dsd_audio_group_gate_mono(NULL, st, 0UL, 0, &out), -1);
        rc |= expect_eq("null-dual", dsd_audio_group_gate_dual(opts, st, 0UL, 0UL, 0, 0, NULL, &out), -1);
        rc |= expect_eq("null-record-mono", dsd_audio_record_gate_mono(opts, NULL, &out), -1);
    }

    // Case 4: Mono per-call recording gate respects block mode.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    rc |= expect_eq("case4-call",
                    seed_call(st, 0U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 500U, 500U, 501U), 1);
    st->mbe_slot_muted[0] = 0;
    rc |= expect_eq("case4-seed-a", seed_policy_group(st, 500U, "B", "REC-BLOCK"), 0);
    {
        int allow = -1;
        rc |= expect_eq("case4-rec-ret", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case4-rec-allow", allow, 0);
    }

    // Case 4b: record=off blocks recording while audio remains allowed.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    rc |= expect_eq("case4b-call",
                    seed_call(st, 0U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 520U, 520U, 521U), 1);
    st->mbe_slot_muted[0] = 0;
    rc |= expect_eq("case4b-append", append_policy_group(st, 520U, "A", "REC-OFF", 1, 0, 1), 0);
    {
        int out = -1;
        int allow = -1;
        rc |= expect_eq("case4b-aud-ret", dsd_audio_group_gate_mono(opts, st, 520UL, 0, &out), 0);
        rc |= expect_eq("case4b-aud-out", out, 0);
        rc |= expect_eq("case4b-rec-ret", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case4b-rec-allow", allow, 0);
    }

    // Case 4c: Matching TG hold overrides explicit media-off policy; non-match blocks.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    rc |= expect_eq("case4c-call",
                    seed_call(st, 0U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 530U, 530U, 531U), 1);
    st->mbe_slot_muted[0] = 0;
    rc |= expect_eq("case4c-append", append_policy_group(st, 530U, "A", "MEDIA-OFF", 0, 0, 0), 0);
    {
        int out = -1;
        int allow = -1;
        st->tg_hold = 530U;
        rc |= expect_eq("case4c-aud-ret-a", dsd_audio_group_gate_mono(opts, st, 530UL, 0, &out), 0);
        rc |= expect_eq("case4c-aud-out-a", out, 0);
        // The hold passes the policy but keeps a mute the caller brought in (crypto, a slot switch).
        rc |= expect_eq("case4c-aud-ret-a-muted", dsd_audio_group_gate_mono(opts, st, 530UL, 1, &out), 0);
        rc |= expect_eq("case4c-aud-out-a-muted", out, 1);
        rc |= expect_eq("case4c-rec-ret-a", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case4c-rec-allow-a", allow, 1);
        st->tg_hold = 531U;
        rc |= expect_eq("case4c-aud-ret-b", dsd_audio_group_gate_mono(opts, st, 530UL, 0, &out), 0);
        rc |= expect_eq("case4c-aud-out-b", out, 1);
        rc |= expect_eq("case4c-rec-ret-b", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case4c-rec-allow-b", allow, 0);
    }

    // Case 5: Mono per-call recording gate uses slot-specific TG/encryption state.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    opts->trunk_use_allow_list = 1;
    st->currentslot = 1;
    rc |= expect_eq("case5-left-call",
                    seed_call(st, 0U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 600U, 600U, 602U), 1);
    rc |= expect_eq("case5-right-call",
                    seed_call(st, 1U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 601U, 601U, 603U), 1);
    st->mbe_slot_muted[0] = 1;
    st->mbe_slot_muted[1] = 0;
    rc |= expect_eq("case5-seed-a", seed_policy_group(st, 601U, "A", "RIGHT-ONLY"), 0);
    {
        int allow = -1;
        rc |= expect_eq("case5-rec-ret", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case5-rec-allow", allow, 1);
    }

    // Case 5b: The slot's verdict gates the recording baseline; the encrypted-audio mute flags reach it only through
    // the verdict the vocoder computed (issue #655).
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    opts->trunk_use_allow_list = 1;
    st->currentslot = 1;
    rc |= expect_eq("case5b-call",
                    seed_call(st, 1U, DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 611U, 611U, 612U), 1);
    st->mbe_slot_muted[1] = 1;
    rc |= expect_eq("case5b-seed-a", seed_policy_group(st, 611U, "A", "ENC-RIGHT"), 0);
    {
        int allow = -1;
        opts->dmr_mute_encR = 0;
        rc |= expect_eq("case5b-rec-ret-a", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case5b-rec-allow-a", allow, 0);
        st->mbe_slot_muted[1] = 0;
        rc |= expect_eq("case5b-rec-ret-b", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case5b-rec-allow-b", allow, 1);
    }

    // Case 6: P25 Phase 2 recording gate follows the per-slot audio-allowed flag.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->synctype = DSD_SYNC_P25P2_POS;
    st->currentslot = 1;
    st->p25_p2_audio_allowed[0] = 0;
    st->p25_p2_audio_allowed[1] = 1;
    // A slot whose audio is allowed has classified clear or decryptable.
    st->p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    {
        int allow = -1;
        rc |= expect_eq("case6-rec-ret", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case6-rec-allow", allow, 1);
    }

    // Case 7: P25p2 decode gate preserves matching TG-hold media override.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    rc |= expect_eq("case7-seed-b", seed_policy_group(st, 700U, "B", "HELD-BLOCKED"), 0);
    rc |=
        expect_eq("case7-call", seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 700U, 700U, 701U), 1);
    st->tg_hold = 700U;
    st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    rc |= expect_eq("case7-held-decode", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 1);
    st->tg_hold = 702U;
    rc |= expect_eq("case7-nonheld-decode", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);

    // Case 8: P25p2 private decode gate evaluates source and target RIDs.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case8-seed-src", seed_policy_group(st, 9002U, "A", "SRC-ALLOW"), 0);
    rc |= expect_eq("case8-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_PRIVATE_VOICE, 9001U, 9001U, 9002U), 1);
    st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    rc |= expect_eq("case8-src-allow", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 1);
    rc |= expect_eq("case8-new-source",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_PRIVATE_VOICE, 9001U, 9001U, 9003U), 1);
    rc |= expect_eq("case8-unknown-private-block", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);
    st->tg_hold = 9003U;
    rc |= expect_eq("case8-source-hold", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 1);

    // Case 9: P25p2 decode gate fails closed under media policy when call metadata is unknown.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    rc |= expect_eq("case9-anon-group-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U, 0U), 1);
    rc |= expect_eq("case9-unknown-group-allowlist", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);
    rc |= expect_eq("case9-anon-private-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_PRIVATE_VOICE, 0U, 0U, 0U), 1);
    rc |= expect_eq("case9-unknown-private-allowlist", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    st->tg_hold = 9100U;
    rc |= expect_eq("case9-unknown-hold", dsd_p25p2_decode_audio_allowed(opts, st, 1, 0), 0);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case9-seed-source", seed_policy_group(st, 9200U, "A", "SRC-ALLOW"), 0);
    st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    rc |= expect_eq("case9-source-only-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U, 9200U), 1);
    rc |= expect_eq("case9-target-zero-gi-unset", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);

    // Case 10: P25 patch-member policy targets are only honored while the OTA SG still owns the active member.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case10-seed-member", seed_policy_group(st, 9401U, "A", "PATCH-MEMBER"), 0);
    st->synctype = DSD_SYNC_P25P2_POS;
    st->currentslot = 0;
    rc |= expect_eq("case10-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9400U, 9401U, 777001U), 1);
    st->p25_p2_audio_allowed[0] = 1U;
    st->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    seed_active_patch_member(st, 9400U, 9401U);
    {
        int out = -1;
        int allow = -1;
        rc |= expect_eq("case10-aud-ret-valid", dsd_audio_group_gate_mono(opts, st, 9400UL, 0, &out), 0);
        rc |= expect_eq("case10-aud-out-valid", out, 0);
        rc |= expect_eq("case10-decode-valid", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 1);
        rc |= expect_eq("case10-rec-ret-valid", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case10-rec-allow-valid", allow, 1);

        st->p25_patch_active[0] = 0U;
        rc |= expect_eq("case10-aud-ret-inactive", dsd_audio_group_gate_mono(opts, st, 9400UL, 0, &out), 0);
        rc |= expect_eq("case10-aud-out-inactive", out, 1);
        rc |= expect_eq("case10-decode-inactive", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);
        rc |= expect_eq("case10-rec-ret-inactive", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case10-rec-allow-inactive", allow, 0);
    }

    // Case 10b: A live member from another SG must not be substituted for changed slot metadata.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case10b-seed-member", seed_policy_group(st, 9501U, "A", "OTHER-PATCH-MEMBER"), 0);
    st->synctype = DSD_SYNC_P25P2_POS;
    st->currentslot = 0;
    rc |= expect_eq("case10b-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9502U, 9501U, 777002U), 1);
    st->p25_p2_audio_allowed[0] = 1U;
    seed_active_patch_member(st, 9500U, 9501U);
    {
        int out = -1;
        int allow = -1;
        rc |= expect_eq("case10b-aud-ret", dsd_audio_group_gate_mono(opts, st, 9502UL, 0, &out), 0);
        rc |= expect_eq("case10b-aud-out", out, 1);
        rc |= expect_eq("case10b-decode", dsd_p25p2_decode_audio_allowed(opts, st, 0, 0), 0);
        rc |= expect_eq("case10b-rec-ret", dsd_audio_record_gate_mono(opts, st, &allow), 0);
        rc |= expect_eq("case10b-rec-allow", allow, 0);
    }

    // Case 10c: Dual-slot P25 SG calls must apply each slot's patched policy TG independently: each slot is judged on
    // its own call's supergroup and members.
    DSD_MEMSET(opts, 0, sizeof(*opts));
    reset_state(st);
    opts->trunk_use_allow_list = 1;
    rc |= expect_eq("case10c-seed-right-member", seed_policy_group(st, 9602U, "A", "RIGHT-PATCH-MEMBER"), 0);
    st->synctype = DSD_SYNC_P25P2_POS;
    rc |= expect_eq("case10c-left-call",
                    seed_call(st, 0U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9600U, 9601U, 777003U), 1);
    rc |= expect_eq("case10c-right-call",
                    seed_call(st, 1U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9610U, 9602U, 777004U), 1);
    st->p25_patch_count = 2;
    for (int i = 0; i < 2; ++i) {
        st->p25_patch_sgid[i] = i == 0 ? 9600U : 9610U;
        st->p25_patch_is_patch[i] = 1U;
        st->p25_patch_active[i] = 1U;
        st->p25_patch_last_update[i] = time(NULL);
        st->p25_patch_wgid_count[i] = 1U;
        st->p25_patch_wgid[i][0] = i == 0 ? 9601U : 9602U;
    }
    {
        int outL = -1;
        int outR = -1;
        rc |= expect_eq("case10c-ret", dsd_audio_group_gate_dual(opts, st, 9600UL, 9610UL, 0, 0, &outL, &outR), 0);
        rc |= expect_eq("case10c-outL", outL, 1);
        rc |= expect_eq("case10c-outR", outR, 0);
        // Both slots on one supergroup that carries the listed member: a slot whose stored member is unlisted is judged
        // on the listed one (keep-or-resolve), so both play.
        rc |= expect_eq("case10c-same-sg-right-call",
                        seed_call(st, 1U, DSD_SYNC_P25P2_POS, DSD_CALL_KIND_GROUP_VOICE, 9600U, 9602U, 777004U), 1);
        st->p25_patch_wgid_count[0] = 2U;
        st->p25_patch_wgid[0][1] = 9602U;
        rc |= expect_eq("case10c-same-sg-ret", dsd_audio_group_gate_dual(opts, st, 9600UL, 9600UL, 0, 0, &outL, &outR),
                        0);
        rc |= expect_eq("case10c-same-sg-outL", outL, 0);
        rc |= expect_eq("case10c-same-sg-outR", outR, 0);
    }

    rc |= test_session_avoid_overrides_hold(opts, st);
    rc |= test_call_skip_mutes_slot(opts, st);
    rc |= test_supergroup_block_mutes_patched_member(opts, st);
    rc |= test_unpublished_call_gate(opts, st);
    rc |= test_p25_record_gate_honors_reverse_mute(opts, st);
    rc |= test_record_gate_protocol_boundaries(opts, st);
    rc |= test_private_audio_policy(opts, st);
    rc |= test_record_unknown_only_gates(opts, st);
    rc |= test_record_unknown_only_p25_policy_target(opts, st);
    rc |= test_record_unknown_only_p25_unmute(opts, st);
    rc |= test_hold_keeps_radio_restrictions(opts, st);
    rc |= test_midcall_source_mute(opts, st);
    rc |= test_midcall_checked_zero_source(opts, st);
    rc |= test_patch_media_keep_or_resolve(opts, st);
    rc |= test_type_c_follow_agrees_with_gate(opts, st);
    if (rc == 0) {
        printf("CORE_AUDIO_GROUP_GATE: OK\n");
    }
    dsd_state_ext_free_all(st);
    free(opts);
    free(st);
    return rc;
}
