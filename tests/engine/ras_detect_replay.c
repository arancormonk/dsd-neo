// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */
/**
 * @file
 * @brief RAS detection on a replayed Capacity Max control channel whose bursts all verify (dmr_t3_ras_cc, no -F).
 *
 * Runs the real engine in process on the arguments dsd-neo would get (argv[1..]). The DMR decoder's two received
 * identity notes for RAS are wrapped at link time: each still runs, and the wrapper samples the record it left. The
 * carrier must be confirmed RAS during the replay (at least one sampled record with DSD_RXID_DMR_RAS set) with every
 * RAS burst verified (no sampled record ever holds DSD_RXID_DMR_RAS_UNVERIFIED). Prints "RAS DETECT REPLAY: OK" on success.
 *
 * With --expect-no-ras as the first argument (consumed here), the replayed carrier is one that uses no RAS: neither note
 * may run at all, so a control channel misread as RAS fails even though a verified-only RAS carrier prints no notice.
 * The run must also have decoded the carrier's control channel: at least one checked site or rest channel noted
 * (dsd_rxid_note_dmr_site() or dsd_rxid_note_dmr_rest_lsn(), wrapped too), so a run that decoded no DMR cannot pass
 * for one that saw no RAS.
 */
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/exitflag.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __real_dsd_rxid_note_dmr_ras(dsd_state* state);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __real_dsd_rxid_note_dmr_ras_unverified(dsd_state* state);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __wrap_dsd_rxid_note_dmr_ras(dsd_state* state);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __wrap_dsd_rxid_note_dmr_ras_unverified(dsd_state* state);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __real_dsd_rxid_note_dmr_site(dsd_state* state, uint8_t trunk, int has_net, uint16_t net, uint16_t site,
                                   uint8_t t3_model, const char* text);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __wrap_dsd_rxid_note_dmr_site(dsd_state* state, uint8_t trunk, int has_net, uint16_t net, uint16_t site,
                                   uint8_t t3_model, const char* text);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __real_dsd_rxid_note_dmr_rest_lsn(dsd_state* state, uint16_t lsn);
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
void __wrap_dsd_rxid_note_dmr_rest_lsn(dsd_state* state, uint16_t lsn);

/* Written on the decoder thread, read after the run has joined it. */
static int g_verified_only; // sampled records that are DMR, RAS and not unverified
static int g_unverified;    // sampled records holding DSD_RXID_DMR_RAS_UNVERIFIED, whichever note left them
static int g_notes;         // calls of either note
static int g_decoded;       // checked DMR sites and rest channels noted

/* Samples the record a note just left. */
static void
sample(const dsd_state* state) {
    g_notes++;
    const uint32_t parts = state->rx_id.valid & (DSD_RXID_DMR_RAS | DSD_RXID_DMR_RAS_UNVERIFIED);
    if ((parts & DSD_RXID_DMR_RAS_UNVERIFIED) != 0U) {
        g_unverified++;
    } else if (state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_DMR && parts == DSD_RXID_DMR_RAS) {
        g_verified_only++;
    }
}

void
__wrap_dsd_rxid_note_dmr_ras(dsd_state* state) {
    __real_dsd_rxid_note_dmr_ras(state);
    sample(state);
}

void
__wrap_dsd_rxid_note_dmr_ras_unverified(dsd_state* state) {
    __real_dsd_rxid_note_dmr_ras_unverified(state);
    sample(state);
}

void
__wrap_dsd_rxid_note_dmr_site(dsd_state* state, uint8_t trunk, int has_net, uint16_t net, uint16_t site,
                              uint8_t t3_model, const char* text) {
    __real_dsd_rxid_note_dmr_site(state, trunk, has_net, net, site, t3_model, text);
    g_decoded++;
}

void
__wrap_dsd_rxid_note_dmr_rest_lsn(dsd_state* state, uint16_t lsn) {
    __real_dsd_rxid_note_dmr_rest_lsn(state, lsn);
    g_decoded++;
}

int
main(int argc, char** argv) {
    int expect_no_ras = 0;
    if (argc >= 2 && strcmp(argv[1], "--expect-no-ras") == 0) {
        expect_no_ras = 1;
        argv[1] = argv[0];
        argv++;
        argc--;
    }
    if (argc < 2) {
        return 2;
    }
    dsd_exitflag_store(0);
    char** args = (char**)calloc((size_t)argc + 1U, sizeof(*args));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int rc = 1;
    if (args != NULL && opts != NULL && state != NULL) {
        for (int i = 0; i < argc; i++) {
            args[i] = argv[i];
        }
        initOpts(opts);
        initState(state);
        /* A state missing a buffer initState() could not allocate cannot decode: it is only freed. */
        if (state->init_failed) {
            DSD_FPRINTF(stderr, "RAS DETECT REPLAY FAIL: the decoder state could not be initialised\n");
        } else if (dsd_runtime_bootstrap(argc, args, opts, state, NULL, &rc) == DSD_BOOTSTRAP_CONTINUE) {
            rc = dsd_engine_run_with_lifecycle(opts, state, NULL);
        }
        freeState(state);
    }
    free(state);
    free(opts);
    free((void*)args);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "RAS DETECT REPLAY FAIL: the run returned %d\n", rc);
        return 1;
    }
    if (expect_no_ras) {
        if (g_notes != 0 || g_decoded == 0) {
            DSD_FPRINTF(stderr, "RAS DETECT REPLAY FAIL: RAS notes %d (want 0), checked sites or rest channels %d\n",
                        g_notes, g_decoded);
            return 1;
        }
        (void)fputs("RAS DETECT REPLAY: OK\n", stdout);
        return 0;
    }
    if (g_verified_only == 0 || g_unverified != 0) {
        DSD_FPRINTF(stderr,
                    "RAS DETECT REPLAY FAIL: verified-only RAS records %d, records with the unverified part %d\n",
                    g_verified_only, g_unverified);
        return 1;
    }
    (void)fputs("RAS DETECT REPLAY: OK\n", stdout);
    return 0;
}
