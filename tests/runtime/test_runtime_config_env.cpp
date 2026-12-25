// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Runtime config environment parsing smoke tests.
 *
 * Validates that selected env-driven knobs are parsed into the typed runtime
 * config with expected defaults and range checks.
 */

#include <cmath>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "test_env.h"

#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
#include <xmmintrin.h>
#endif

#define setenv   dsd_test_setenv
#define unsetenv dsd_test_unsetenv

static int
expect_int_eq(int actual, int expected, int rc, const char* name) {
    if (actual != expected) {
        DSD_FPRINTF(stderr, "FAIL(%d): %s expected %d got %d\n", rc, name, expected, actual);
        return rc;
    }
    return 0;
}

static int
expect_long_eq(long actual, long expected, int rc, const char* name) {
    if (actual != expected) {
        DSD_FPRINTF(stderr, "FAIL(%d): %s expected %ld got %ld\n", rc, name, expected, actual);
        return rc;
    }
    return 0;
}

/* Fails unless @p actual is within @p tol of @p expected: a NaN on either side is never within (issue #1037 B22: the
   old `fabs(a - e) > tol` was false for a NaN, so a NaN passed). */
static int
expect_double_close(double actual, double expected, double tol, int rc, const char* name) {
    if (!(std::fabs(actual - expected) <= tol)) {
        DSD_FPRINTF(stderr, "FAIL(%d): %s expected %.9g got %.9g (tol=%.9g)\n", rc, name, expected, actual, tol);
        return rc;
    }
    return 0;
}

static int
expect_str_eq(const char* actual, const char* expected, int rc, const char* name) {
    if (!actual || !expected || strcmp(actual, expected) != 0) {
        DSD_FPRINTF(stderr, "FAIL(%d): %s expected '%s' got '%s'\n", rc, name, expected ? expected : "(null)",
                    actual ? actual : "(null)");
        return rc;
    }
    return 0;
}

static int
expect(int cond, int rc, const char* msg) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL(%d): %s\n", rc, msg);
        return rc;
    }
    return 0;
}

static void
unset_all_runtime_env(void) {
    /*
     * Keep this list exhaustive so each test starts from the same environment.
     * Runtime config uses process-wide state, so stale variables would make later
     * assertions depend on execution order.
     */
    const char* vars[] = {
        "DSD_NEO_AUDIO_LPF",
        "DSD_NEO_AUTO_PPM",
        "DSD_NEO_AUTO_PPM_FREEZE",
        "DSD_NEO_AUTO_PPM_PWR_DB",
        "DSD_NEO_AUTO_PPM_SNR_DB",
        "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ",
        "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM",
        "DSD_NEO_CACHE_DIR",
        "DSD_NEO_CC_CACHE",
        "DSD_NEO_CHANNEL_LPF",
        "DSD_NEO_COMBINE_ROT",
        "DSD_NEO_CONFIG",
        "DSD_NEO_CPU_DEMOD",
        "DSD_NEO_CPU_DONGLE",
        "DSD_NEO_CPU_USB",
        "DSD_NEO_CQPSK",
        "DSD_NEO_CQPSK_SYNC_INV",
        "DSD_NEO_CQPSK_SYNC_NEG",
        "DSD_NEO_DEBUG_CQPSK",
        "DSD_NEO_DEBUG_SYMBOL_TIMING",
        "DSD_NEO_DEBUG_SYNC",
        "DSD_NEO_DEEMPH",
        "DSD_NEO_DISABLE_FS4_SHIFT",
        "DSD_NEO_DMR_GRANT_TIMEOUT",
        "DSD_NEO_DMR_HANGTIME",
        "DSD_NEO_DMR_T3_CALC_CSV",
        "DSD_NEO_DMR_T3_CC_FREQ",
        "DSD_NEO_DMR_T3_CC_LCN",
        "DSD_NEO_DMR_T3_HEUR",
        "DSD_NEO_DMR_T3_START_LCN",
        "DSD_NEO_DMR_T3_STEP_HZ",
        "DSD_NEO_FTZ_DAZ",
        "DSD_NEO_INPUT_VOLUME",
        "DSD_NEO_INPUT_WARN_DB",
        "DSD_NEO_IQ_DC_BLOCK",
        "DSD_NEO_IQ_DC_SHIFT",
        "DSD_NEO_NO_BOOTSTRAP",
        "DSD_NEO_NO_SIGNAL_HANDLERS",
        "DSD_NEO_OUTPUT_CLEAR_ON_RETUNE",
        "DSD_NEO_P25_AFC_STATUS_GATE",
        "DSD_NEO_P25_CC_GRACE",
        "DSD_NEO_P25_FORCE_RELEASE_EXTRA",
        "DSD_NEO_P25_FORCE_RELEASE_MARGIN",
        "DSD_NEO_P25_GRANT_TIMEOUT",
        "DSD_NEO_P25_GRANT_VOICE_TO",
        "DSD_NEO_P25_HANGTIME",
        "DSD_NEO_P25_MAC_HOLD",
        "DSD_NEO_P25_MIN_FOLLOW_DWELL",
        "DSD_NEO_P25P1_ERR_HOLD_PCT",
        "DSD_NEO_P25P1_ERR_HOLD_S",
        "DSD_NEO_P25_SOFT_ERASURE_THRESHOLD",
        "DSD_NEO_P25_SOFT_HARD_OVERRIDE",
        "DSD_NEO_P25_VC_GRACE",
        "DSD_NEO_P25_VOICE_HOLD",
        "DSD_NEO_P25_WD_MS",
        "DSD_NEO_P25P1_SOFT_ERASURE_THRESHOLD",
        "DSD_NEO_P25P2_SOFT_ERASURE_THRESHOLD",
        "DSD_NEO_PDU_JSON",
        "DSD_NEO_RESAMP",
        "DSD_NEO_RETUNE_DRAIN_MS",
        "DSD_NEO_RETUNE_MUTE_MS",
        "DSD_NEO_RIGCTL_RCVTIMEO",
        "DSD_NEO_RTL_AGC",
        "DSD_NEO_RTL_DIRECT",
        "DSD_NEO_RTL_IF_GAINS",
        "DSD_NEO_RTL_OFFSET_TUNING",
        "DSD_NEO_RTL_TESTMODE",
        "DSD_NEO_RTL_VERIFY",
        "DSD_NEO_RTL_VERIFY_ATTEMPTS",
        "DSD_NEO_RTL_XTAL_HZ",
        "DSD_NEO_RT_PRIO_DEMOD",
        "DSD_NEO_RT_PRIO_DONGLE",
        "DSD_NEO_RT_PRIO_USB",
        "DSD_NEO_RT_SCHED",
        "DSD_NEO_SNR_SQL_DB",
        "DSD_NEO_SYNC_WARMSTART",
        "DSD_NEO_TCP_AUTOTUNE",
        "DSD_NEO_TCP_BUFSZ",
        "DSD_NEO_TCPIN_BACKOFF_MS",
        "DSD_NEO_TG_PREEMPT_COOLDOWN_MS",
        "DSD_NEO_TG_PREEMPT_MIN_DWELL_MS",
        "DSD_NEO_TCP_MAX_TIMEOUTS",
        "DSD_NEO_TCP_PREBUF_MS",
        "DSD_NEO_TCP_RCVBUF",
        "DSD_NEO_TCP_RCVTIMEO",
        "DSD_NEO_TCP_STATS",
        "DSD_NEO_TCP_WAITALL",
        "DSD_NEO_TED_GAIN",
        "DSD_NEO_TUNER_AUTOGAIN",
        "DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO",
        "DSD_NEO_TUNER_AUTOGAIN_PROBE_MS",
        "DSD_NEO_TUNER_AUTOGAIN_SEED_DB",
        "DSD_NEO_TUNER_AUTOGAIN_SPEC_SNR_DB",
        "DSD_NEO_TUNER_AUTOGAIN_UP_PERSIST",
        "DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB",
        "DSD_NEO_TUNER_BW_HZ",
        "DSD_NEO_TUNER_XTAL_HZ",
        "DSD_NEO_WINDOW_FREEZE",
        NULL,
    };

    for (int i = 0; vars[i] != NULL; i++) {
        unsetenv(vars[i]);
    }
}

static int
expect_backoff(int is_set, int value, int rc_base) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = 0;
    rc = expect(cfg != NULL, rc_base + 0, "dsd_neo_get_config returned NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect(cfg->tcpin_backoff_ms_is_set == is_set, rc_base + 1, "tcpin_backoff_ms_is_set mismatch");
    if (rc != 0) {
        return rc;
    }
    rc = expect(cfg->tcpin_backoff_ms == value, rc_base + 2, "tcpin_backoff_ms mismatch");
    if (rc != 0) {
        return rc;
    }
    return 0;
}

/* Issue #637: a later init that turns DSD_NEO_NO_SIGNAL_HANDLERS on or off publishes the change; the snapshot comparison
   used to leave the field out, so the earlier snapshot stayed in force. */
static int
test_no_signal_handlers_republished(void) {
    unsetenv("DSD_NEO_NO_SIGNAL_HANDLERS");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 90, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->no_signal_handlers_enable, 0, 91, "no_signal_handlers_enable (unset)");
    if (rc != 0) {
        return rc;
    }
    setenv("DSD_NEO_NO_SIGNAL_HANDLERS", "1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->no_signal_handlers_is_set, 1, 92, "no_signal_handlers_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->no_signal_handlers_enable, 1, 93, "no_signal_handlers_enable (1)");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_NO_SIGNAL_HANDLERS");
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    return expect_int_eq(cfg->no_signal_handlers_enable, 0, 94, "no_signal_handlers_enable (unset again)");
}

static int
test_tcp_rcvtimeo_ms(void) {
    unsetenv("DSD_NEO_TCP_RCVTIMEO");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 100, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvtimeo_is_set, 0, 101, "tcp_rcvtimeo_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvtimeo_ms, 2000, 102, "tcp_rcvtimeo_ms (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCP_RCVTIMEO", "100", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_rcvtimeo_is_set, 1, 110, "tcp_rcvtimeo_is_set (100)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvtimeo_ms, 100, 111, "tcp_rcvtimeo_ms (100)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCP_RCVTIMEO", "99", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_rcvtimeo_is_set, 0, 120, "tcp_rcvtimeo_is_set (99)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvtimeo_ms, 2000, 121, "tcp_rcvtimeo_ms (99)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCP_RCVTIMEO");
    return 0;
}

static int
test_tcp_rcvbuf_bytes(void) {
    unsetenv("DSD_NEO_TCP_RCVBUF");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 200, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvbuf_is_set, 0, 201, "tcp_rcvbuf_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvbuf_bytes, 4 * 1024 * 1024, 202, "tcp_rcvbuf_bytes (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCP_RCVBUF", "12345", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_rcvbuf_is_set, 1, 210, "tcp_rcvbuf_is_set (12345)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_rcvbuf_bytes, 12345, 211, "tcp_rcvbuf_bytes (12345)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCP_RCVBUF");
    return 0;
}

static int
test_tcp_autotune_enable(void) {
    unsetenv("DSD_NEO_TCP_AUTOTUNE");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 300, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_autotune_is_set, 0, 301, "tcp_autotune_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_autotune_enable, 0, 302, "tcp_autotune_enable (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCP_AUTOTUNE", "1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_autotune_is_set, 1, 310, "tcp_autotune_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_autotune_enable, 1, 311, "tcp_autotune_enable (1)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCP_AUTOTUNE", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_autotune_is_set, 1, 320, "tcp_autotune_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_autotune_enable, 0, 321, "tcp_autotune_enable (0)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCP_AUTOTUNE");
    return 0;
}

static int
test_rtl_direct_mode(void) {
    unsetenv("DSD_NEO_RTL_DIRECT");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 400, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_direct_is_set, 0, 401, "rtl_direct_is_set (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RTL_DIRECT", "I", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_direct_is_set, 1, 410, "rtl_direct_is_set (I)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_direct_mode, 1, 411, "rtl_direct_mode (I)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RTL_DIRECT", "Q", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_direct_is_set, 1, 420, "rtl_direct_is_set (Q)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_direct_mode, 2, 421, "rtl_direct_mode (Q)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RTL_DIRECT", "bogus", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_direct_is_set, 1, 430, "rtl_direct_is_set (bogus)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_direct_mode, 0, 431, "rtl_direct_mode (bogus)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_RTL_DIRECT");
    return 0;
}

static int
test_tuner_bw_hz(void) {
    unsetenv("DSD_NEO_TUNER_BW_HZ");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 500, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_bw_hz_is_set, 0, 501, "tuner_bw_hz_is_set (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TUNER_BW_HZ", "auto", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tuner_bw_hz_is_set, 1, 510, "tuner_bw_hz_is_set (auto)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_bw_hz, 0, 511, "tuner_bw_hz (auto)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TUNER_BW_HZ", "20000000", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tuner_bw_hz_is_set, 1, 520, "tuner_bw_hz_is_set (20000000)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_bw_hz, 20000000, 521, "tuner_bw_hz (20000000)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TUNER_BW_HZ", "20000001", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tuner_bw_hz_is_set, 0, 530, "tuner_bw_hz_is_set (20000001)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TUNER_BW_HZ");
    return 0;
}

static int
test_p25_watchdog_ms(void) {
    unsetenv("DSD_NEO_P25_WD_MS");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 600, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_wd_ms_is_set, 0, 601, "p25_wd_ms_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_wd_ms, 0, 602, "p25_wd_ms (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_P25_WD_MS", "20", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->p25_wd_ms_is_set, 1, 610, "p25_wd_ms_is_set (20)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_wd_ms, 20, 611, "p25_wd_ms (20)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_P25_WD_MS", "19", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->p25_wd_ms_is_set, 0, 620, "p25_wd_ms_is_set (19)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_wd_ms, 0, 621, "p25_wd_ms (19)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_P25_WD_MS");
    return 0;
}

static int
test_dmr_t3_heur_apply(void) {
    static dsd_opts opts;
    opts = {};
    opts.dmr_t3_heuristic_fill = 7; /* sentinel */

    unsetenv("DSD_NEO_DMR_T3_HEUR");
    dsd_neo_config_init();
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), &opts, NULL);
    int rc = expect_int_eq(opts.dmr_t3_heuristic_fill, 7, 700, "dmr_t3_heuristic_fill unchanged when unset");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_DMR_T3_HEUR", "1", 1);
    dsd_neo_config_init();
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), &opts, NULL);
    rc = expect_int_eq(opts.dmr_t3_heuristic_fill, 1, 710, "dmr_t3_heuristic_fill (1)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_DMR_T3_HEUR", "0", 1);
    dsd_neo_config_init();
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), &opts, NULL);
    rc = expect_int_eq(opts.dmr_t3_heuristic_fill, 0, 720, "dmr_t3_heuristic_fill (0)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_DMR_T3_HEUR");
    return 0;
}

static int
test_p25_afc_status_gate_apply(void) {
    static dsd_opts opts;
    opts = {};
    opts.p25_afc_status_gate_enable = 7; /* sentinel */

    unsetenv("DSD_NEO_P25_AFC_STATUS_GATE");
    dsd_neo_config_init();
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), &opts, NULL);
    int rc = expect_int_eq(opts.p25_afc_status_gate_enable, 7, 730, "p25_afc_status_gate unchanged when unset");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_P25_AFC_STATUS_GATE", "1", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->p25_afc_status_gate_is_set, 1, 731, "p25_afc_status_gate_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_afc_status_gate_enable, 1, 732, "p25_afc_status_gate_enable (1)");
    if (rc != 0) {
        return rc;
    }
    dsd_apply_runtime_config_to_opts(cfg, &opts, NULL);
    rc = expect_int_eq(opts.p25_afc_status_gate_enable, 1, 733, "opts p25_afc_status_gate_enable (1)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_P25_AFC_STATUS_GATE", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->p25_afc_status_gate_is_set, 1, 734, "p25_afc_status_gate_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_afc_status_gate_enable, 0, 735, "p25_afc_status_gate_enable (0)");
    if (rc != 0) {
        return rc;
    }
    dsd_apply_runtime_config_to_opts(cfg, &opts, NULL);
    rc = expect_int_eq(opts.p25_afc_status_gate_enable, 0, 736, "opts p25_afc_status_gate_enable (0)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_P25_AFC_STATUS_GATE");
    return 0;
}

static int
test_cache_dir_default(void) {
    const char* prev_home = getenv("HOME"); /* the process value, to put back */
    char saved_home[1024];
    saved_home[0] = '\0';
    if (prev_home && *prev_home) {
        DSD_SNPRINTF(saved_home, sizeof saved_home, "%s", prev_home);
        saved_home[sizeof saved_home - 1] = '\0';
    }

    setenv("HOME", "/tmp/dsdneo_test_home", 1);
    unsetenv("DSD_NEO_CACHE_DIR");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 800, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_str_eq(cfg->cache_dir, "/tmp/dsdneo_test_home/.cache/dsd-neo", 801, "cache_dir default");
    if (rc != 0) {
        return rc;
    }

    if (saved_home[0]) {
        setenv("HOME", saved_home, 1);
    } else {
        unsetenv("HOME");
    }
    unsetenv("DSD_NEO_CACHE_DIR");
    return 0;
}

static int
test_cache_dir_override(void) {
    unsetenv("DSD_NEO_CACHE_DIR");
    setenv("DSD_NEO_CACHE_DIR", "/tmp/dsdneo_cache_override", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 900, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cache_dir_is_set, 1, 901, "cache_dir_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_str_eq(cfg->cache_dir, "/tmp/dsdneo_cache_override", 902, "cache_dir override");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_CACHE_DIR");
    return 0;
}

static int
test_config_path_env(void) {
    unsetenv("DSD_NEO_CONFIG");
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 910, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->config_path_is_set, 0, 911, "config_path_is_set (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CONFIG", "/tmp/dsdneo_test.ini", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->config_path_is_set, 1, 912, "config_path_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_str_eq(cfg->config_path, "/tmp/dsdneo_test.ini", 913, "config_path");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_CONFIG");
    return 0;
}

static int
test_cc_cache_env(void) {
    unsetenv("DSD_NEO_CC_CACHE");
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 920, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cc_cache_is_set, 0, 921, "cc_cache_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cc_cache_enable, 1, 922, "cc_cache_enable (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CC_CACHE", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cc_cache_is_set, 1, 930, "cc_cache_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cc_cache_enable, 0, 931, "cc_cache_enable (0)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CC_CACHE", "1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cc_cache_is_set, 1, 940, "cc_cache_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cc_cache_enable, 1, 941, "cc_cache_enable (1)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_CC_CACHE");
    return 0;
}

static int
test_rt_sched_affinity_env(void) {
    /*
     * Real-time scheduling and CPU affinity use paired enable/value fields.
     * The first pass verifies accepted values; the later passes prove disabled
     * priority and CPU sentinel values clear their is_set flags.
     */
    setenv("DSD_NEO_RT_SCHED", "1", 1);
    setenv("DSD_NEO_RT_PRIO_USB", "80", 1);
    setenv("DSD_NEO_RT_PRIO_DONGLE", "81", 1);
    setenv("DSD_NEO_RT_PRIO_DEMOD", "82", 1);
    setenv("DSD_NEO_CPU_USB", "1", 1);
    setenv("DSD_NEO_CPU_DONGLE", "2", 1);
    setenv("DSD_NEO_CPU_DEMOD", "3", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 950, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_sched_is_set, 1, 951, "rt_sched_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_sched_enable, 1, 952, "rt_sched_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_usb_is_set, 1, 953, "rt_prio_usb_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_usb, 80, 954, "rt_prio_usb");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_dongle_is_set, 1, 955, "rt_prio_dongle_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_dongle, 81, 956, "rt_prio_dongle");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_demod_is_set, 1, 957, "rt_prio_demod_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rt_prio_demod, 82, 958, "rt_prio_demod");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_usb_is_set, 1, 959, "cpu_usb_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_usb, 1, 960, "cpu_usb");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_dongle_is_set, 1, 961, "cpu_dongle_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_dongle, 2, 962, "cpu_dongle");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_demod_is_set, 1, 963, "cpu_demod_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cpu_demod, 3, 964, "cpu_demod");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RT_SCHED", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rt_sched_enable, 0, 970, "rt_sched_enable (0)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RT_PRIO_USB", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rt_prio_usb_is_set, 0, 971, "rt_prio_usb_is_set (0)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CPU_USB", "-1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cpu_usb_is_set, 0, 972, "cpu_usb_is_set (-1)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_RT_SCHED");
    unsetenv("DSD_NEO_RT_PRIO_USB");
    unsetenv("DSD_NEO_RT_PRIO_DONGLE");
    unsetenv("DSD_NEO_RT_PRIO_DEMOD");
    unsetenv("DSD_NEO_CPU_USB");
    unsetenv("DSD_NEO_CPU_DONGLE");
    unsetenv("DSD_NEO_CPU_DEMOD");
    return 0;
}

static int
test_bootstrap_debug_env(void) {
    setenv("DSD_NEO_FTZ_DAZ", "1", 1);
    setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    setenv("DSD_NEO_DEBUG_SYNC", "1", 1);
    setenv("DSD_NEO_DEBUG_CQPSK", "1", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 980, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->ftz_daz_is_set, 1, 981, "ftz_daz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->ftz_daz_enable, 1, 982, "ftz_daz_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->no_bootstrap_is_set, 1, 983, "no_bootstrap_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->no_bootstrap_enable, 1, 984, "no_bootstrap_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_sync_is_set, 1, 985, "debug_sync_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_sync_enable, 1, 986, "debug_sync_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_cqpsk_is_set, 1, 987, "debug_cqpsk_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_cqpsk_enable, 1, 988, "debug_cqpsk_enable");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_FTZ_DAZ", "0", 1);
    setenv("DSD_NEO_NO_BOOTSTRAP", "0", 1);
    setenv("DSD_NEO_DEBUG_SYNC", "0", 1);
    setenv("DSD_NEO_DEBUG_CQPSK", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->ftz_daz_enable, 0, 990, "ftz_daz_enable (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->no_bootstrap_enable, 0, 991, "no_bootstrap_enable (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_sync_enable, 0, 992, "debug_sync_enable (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_cqpsk_enable, 0, 993, "debug_cqpsk_enable (0)");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_FTZ_DAZ");
    unsetenv("DSD_NEO_NO_BOOTSTRAP");
    unsetenv("DSD_NEO_DEBUG_SYNC");
    unsetenv("DSD_NEO_DEBUG_CQPSK");
    return 0;
}

/* A level, not a toggle: 1 is one line per accepted sync, 2 adds the per-sample trace. */
static int
test_symbol_timing_debug_env(void) {
    unsetenv("DSD_NEO_DEBUG_SYMBOL_TIMING");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1400, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_symbol_timing_is_set, 0, 1401, "debug_symbol_timing_is_set (default)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->debug_symbol_timing, 0, 1402, "debug_symbol_timing (default)");
    if (rc != 0) {
        return rc;
    }

    static const struct {
        const char* value;
        int expect_is_set;
        int expect_level;
        int code;
    } cases[] = {
        {"1", 1, 1, 1403},
        {"2", 1, 2, 1404},
        {"0", 1, 0, 1405},
        /* Truthy words select the quiet level rather than the firehose. */
        {"true", 1, 1, 1406},
        {"no", 1, 0, 1407},
        /* Out of range and unparseable values are ignored, as the CQPSK toggle does. */
        {"3", 0, 0, 1408},
        {"banana", 0, 0, 1409},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        setenv("DSD_NEO_DEBUG_SYMBOL_TIMING", cases[i].value, 1);
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
        rc = expect_int_eq(cfg->debug_symbol_timing_is_set, cases[i].expect_is_set, cases[i].code,
                           "debug_symbol_timing_is_set");
        if (rc != 0) {
            return rc;
        }
        rc = expect_int_eq(cfg->debug_symbol_timing, cases[i].expect_level, cases[i].code, "debug_symbol_timing");
        if (rc != 0) {
            return rc;
        }
    }

    unsetenv("DSD_NEO_DEBUG_SYMBOL_TIMING");
    return 0;
}

static int
test_cqpsk_sync_env(void) {
    unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1000, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_is_set, 0, 1001, "cqpsk_is_set (default)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CQPSK", "1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cqpsk_is_set, 1, 1010, "cqpsk_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_enable, 1, 1011, "cqpsk_enable (1)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CQPSK", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cqpsk_is_set, 1, 1020, "cqpsk_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_enable, 0, 1021, "cqpsk_enable (0)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CQPSK", "bogus", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cqpsk_is_set, 0, 1030, "cqpsk_is_set (bogus)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CQPSK_SYNC_INV", "1", 1);
    setenv("DSD_NEO_CQPSK_SYNC_NEG", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->cqpsk_sync_inv_is_set, 1, 1040, "cqpsk_sync_inv_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_sync_inv, 1, 1041, "cqpsk_sync_inv");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_sync_neg_is_set, 1, 1042, "cqpsk_sync_neg_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->cqpsk_sync_neg, 0, 1043, "cqpsk_sync_neg");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_CQPSK");
    unsetenv("DSD_NEO_CQPSK_SYNC_INV");
    unsetenv("DSD_NEO_CQPSK_SYNC_NEG");
    return 0;
}

static int
test_compat_runtime_switches(void) {
    unsetenv("DSD_NEO_SYNC_WARMSTART");
    unsetenv("DSD_NEO_COMBINE_ROT");
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1050, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->sync_warmstart_is_set, 0, 1051, "sync warm-start default source");
    rc |= expect_int_eq(cfg->sync_warmstart_enable, 1, 1052, "sync warm-start default enabled");
    rc |= expect_int_eq(cfg->combine_rot_is_set, 0, 1053, "combine rotation default source");
    rc |= expect_int_eq(cfg->combine_rot, 1, 1054, "combine rotation default enabled");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_SYNC_WARMSTART", "0", 1);
    setenv("DSD_NEO_COMBINE_ROT", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->sync_warmstart_is_set, 1, 1060, "sync warm-start disabled source");
    rc |= expect_int_eq(cfg->sync_warmstart_enable, 0, 1061, "sync warm-start disabled");
    rc |= expect_int_eq(cfg->combine_rot_is_set, 1, 1062, "combine rotation disabled source");
    rc |= expect_int_eq(cfg->combine_rot, 0, 1063, "combine rotation disabled");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_SYNC_WARMSTART", "1", 1);
    setenv("DSD_NEO_COMBINE_ROT", "1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->sync_warmstart_enable, 1, 1070, "sync warm-start enabled");
    rc |= expect_int_eq(cfg->combine_rot, 1, 1071, "combine rotation enabled");

    unsetenv("DSD_NEO_SYNC_WARMSTART");
    unsetenv("DSD_NEO_COMBINE_ROT");
    return rc;
}

static int
test_protocol_env_knobs(void) {
    /*
     * Protocol timing, soft-decision thresholds, and input gain knobs share the
     * same environment parser but have different ranges. This single pass loads
     * representative valid values before the invalid-range checks below.
     */
    setenv("DSD_NEO_DMR_HANGTIME", "3.5", 1);
    setenv("DSD_NEO_DMR_GRANT_TIMEOUT", "5.5", 1);

    setenv("DSD_NEO_P25_HANGTIME", "3.0", 1);
    setenv("DSD_NEO_P25_GRANT_TIMEOUT", "4.0", 1);
    setenv("DSD_NEO_P25_CC_GRACE", "6.0", 1);
    setenv("DSD_NEO_P25_VC_GRACE", "1.0", 1);
    setenv("DSD_NEO_P25_MAC_HOLD", "2.5", 1);
    setenv("DSD_NEO_P25_VOICE_HOLD", "1.0", 1);

    setenv("DSD_NEO_P25_MIN_FOLLOW_DWELL", "1.0", 1);
    setenv("DSD_NEO_P25_GRANT_VOICE_TO", "2.0", 1);
    setenv("DSD_NEO_P25_FORCE_RELEASE_EXTRA", "4.0", 1);
    setenv("DSD_NEO_P25_FORCE_RELEASE_MARGIN", "5.0", 1);
    setenv("DSD_NEO_P25P1_ERR_HOLD_PCT", "6.0", 1);
    setenv("DSD_NEO_P25P1_ERR_HOLD_S", "7.0", 1);
    setenv("DSD_NEO_P25_SOFT_ERASURE_THRESHOLD", "70", 1);
    setenv("DSD_NEO_P25P1_SOFT_ERASURE_THRESHOLD", "71", 1);
    setenv("DSD_NEO_P25P2_SOFT_ERASURE_THRESHOLD", "72", 1);
    setenv("DSD_NEO_P25_SOFT_HARD_OVERRIDE", "0", 1);

    setenv("DSD_NEO_INPUT_VOLUME", "2", 1);
    setenv("DSD_NEO_INPUT_WARN_DB", "-10.0", 1);

    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1100, "cfg NULL");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->dmr_hangtime_is_set, 1, 1101, "dmr_hangtime_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->dmr_hangtime_s, 3.5, 1e-9, 1102, "dmr_hangtime_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_grant_timeout_is_set, 1, 1103, "dmr_grant_timeout_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->dmr_grant_timeout_s, 5.5, 1e-9, 1104, "dmr_grant_timeout_s");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->p25_hangtime_is_set, 1, 1110, "p25_hangtime_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_hangtime_s, 3.0, 1e-9, 1111, "p25_hangtime_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_grant_timeout_is_set, 1, 1112, "p25_grant_timeout_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_grant_timeout_s, 4.0, 1e-9, 1113, "p25_grant_timeout_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_cc_grace_is_set, 1, 1114, "p25_cc_grace_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_cc_grace_s, 6.0, 1e-9, 1115, "p25_cc_grace_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_vc_grace_is_set, 1, 1116, "p25_vc_grace_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_vc_grace_s, 1.0, 1e-9, 1117, "p25_vc_grace_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_mac_hold_is_set, 1, 1120, "p25_mac_hold_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_mac_hold_s, 2.5, 1e-9, 1121, "p25_mac_hold_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_voice_hold_is_set, 1, 1122, "p25_voice_hold_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_voice_hold_s, 1.0, 1e-9, 1123, "p25_voice_hold_s");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->p25_min_follow_dwell_is_set, 1, 1130, "p25_min_follow_dwell_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_min_follow_dwell_s, 1.0, 1e-9, 1131, "p25_min_follow_dwell_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_grant_voice_to_is_set, 1, 1132, "p25_grant_voice_to_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_grant_voice_to_s, 2.0, 1e-9, 1133, "p25_grant_voice_to_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_force_release_extra_is_set, 1, 1136, "p25_force_release_extra_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_force_release_extra_s, 4.0, 1e-9, 1137, "p25_force_release_extra_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_force_release_margin_is_set, 1, 1138, "p25_force_release_margin_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25_force_release_margin_s, 5.0, 1e-9, 1139, "p25_force_release_margin_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p1_err_hold_pct_is_set, 1, 1140, "p25p1_err_hold_pct_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25p1_err_hold_pct, 6.0, 1e-9, 1141, "p25p1_err_hold_pct");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p1_err_hold_s_is_set, 1, 1142, "p25p1_err_hold_s_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->p25p1_err_hold_s, 7.0, 1e-9, 1143, "p25p1_err_hold_s");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_soft_erasure_threshold_is_set, 1, 1144, "p25_soft_erasure_threshold_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_soft_erasure_threshold, 70, 1145, "p25_soft_erasure_threshold");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p1_soft_erasure_threshold_is_set, 1, 1146, "p25p1_soft_erasure_threshold_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p1_soft_erasure_threshold, 71, 1147, "p25p1_soft_erasure_threshold");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p2_soft_erasure_threshold_is_set, 1, 1148, "p25p2_soft_erasure_threshold_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25p2_soft_erasure_threshold, 72, 1149, "p25p2_soft_erasure_threshold");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_soft_hard_override_is_set, 1, 1150, "p25_soft_hard_override_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->p25_soft_hard_override_enable, 0, 1151, "p25_soft_hard_override_enable");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->input_volume_is_set, 1, 1160, "input_volume_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->input_volume_multiplier, 2, 1161, "input_volume_multiplier");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->input_warn_db_is_set, 1, 1162, "input_warn_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->input_warn_db, -10.0, 1e-9, 1163, "input_warn_db");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_DMR_HANGTIME");
    unsetenv("DSD_NEO_DMR_GRANT_TIMEOUT");

    unsetenv("DSD_NEO_P25_HANGTIME");
    unsetenv("DSD_NEO_P25_GRANT_TIMEOUT");
    unsetenv("DSD_NEO_P25_CC_GRACE");
    unsetenv("DSD_NEO_P25_VC_GRACE");
    unsetenv("DSD_NEO_P25_MAC_HOLD");
    unsetenv("DSD_NEO_P25_VOICE_HOLD");

    unsetenv("DSD_NEO_P25_MIN_FOLLOW_DWELL");
    unsetenv("DSD_NEO_P25_GRANT_VOICE_TO");
    unsetenv("DSD_NEO_P25_FORCE_RELEASE_EXTRA");
    unsetenv("DSD_NEO_P25_FORCE_RELEASE_MARGIN");
    unsetenv("DSD_NEO_P25P1_ERR_HOLD_PCT");
    unsetenv("DSD_NEO_P25P1_ERR_HOLD_S");
    unsetenv("DSD_NEO_P25_SOFT_ERASURE_THRESHOLD");
    unsetenv("DSD_NEO_P25P1_SOFT_ERASURE_THRESHOLD");
    unsetenv("DSD_NEO_P25P2_SOFT_ERASURE_THRESHOLD");
    unsetenv("DSD_NEO_P25_SOFT_HARD_OVERRIDE");

    unsetenv("DSD_NEO_INPUT_VOLUME");
    unsetenv("DSD_NEO_INPUT_WARN_DB");

    /*
     * Invalid ranges are ignored and defaults remain visible in the active
     * runtime snapshot.
     */
    setenv("DSD_NEO_DMR_HANGTIME", "10.1", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->dmr_hangtime_is_set, 0, 1200, "dmr_hangtime_is_set (10.1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->dmr_hangtime_s, 2.0, 1e-9, 1201, "dmr_hangtime_s default");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_DMR_HANGTIME");

    setenv("DSD_NEO_INPUT_VOLUME", "17", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->input_volume_is_set, 0, 1202, "input_volume_is_set (17)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->input_volume_multiplier, 1, 1203, "input_volume_multiplier default");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_INPUT_VOLUME");

    setenv("DSD_NEO_INPUT_WARN_DB", "-20junk", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->input_warn_db_is_set, 0, 1204, "input_warn_db_is_set trailing junk");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->input_warn_db, -40.0, 1e-9, 1205, "input_warn_db default trailing junk");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_INPUT_WARN_DB");

    return 0;
}

static int
test_dmr_t3_tools_env(void) {
    setenv("DSD_NEO_DMR_T3_CALC_CSV", "/tmp/dsdneo_t3.csv", 1);
    setenv("DSD_NEO_DMR_T3_STEP_HZ", "12500", 1);
    setenv("DSD_NEO_DMR_T3_CC_LCN", "10", 1);
    setenv("DSD_NEO_DMR_T3_START_LCN", "11", 1);
    setenv("DSD_NEO_DMR_T3_CC_FREQ", "851.0", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1250, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_calc_csv_is_set, 1, 1251, "dmr_t3_calc_csv_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_str_eq(cfg->dmr_t3_calc_csv, "/tmp/dsdneo_t3.csv", 1252, "dmr_t3_calc_csv");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_step_hz_is_set, 1, 1253, "dmr_t3_step_hz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_step_hz, 12500L, 1254, "dmr_t3_step_hz");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_cc_lcn_is_set, 1, 1255, "dmr_t3_cc_lcn_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_cc_lcn, 10L, 1256, "dmr_t3_cc_lcn");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_start_lcn_is_set, 1, 1257, "dmr_t3_start_lcn_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_start_lcn, 11L, 1258, "dmr_t3_start_lcn");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_cc_freq_is_set, 1, 1259, "dmr_t3_cc_freq_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_cc_freq_hz, 851000000L, 1260, "dmr_t3_cc_freq_hz");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_DMR_T3_CALC_CSV");
    unsetenv("DSD_NEO_DMR_T3_STEP_HZ");
    unsetenv("DSD_NEO_DMR_T3_CC_LCN");
    unsetenv("DSD_NEO_DMR_T3_START_LCN");
    unsetenv("DSD_NEO_DMR_T3_CC_FREQ");

    setenv("DSD_NEO_DMR_T3_STEP_HZ", "0", 1);
    setenv("DSD_NEO_DMR_T3_CC_FREQ", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->dmr_t3_step_hz_is_set, 0, 1270, "dmr_t3_step_hz_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_step_hz, 0L, 1271, "dmr_t3_step_hz default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_cc_freq_is_set, 0, 1272, "dmr_t3_cc_freq_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_long_eq(cfg->dmr_t3_cc_freq_hz, 0L, 1273, "dmr_t3_cc_freq_hz default");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_DMR_T3_STEP_HZ");
    unsetenv("DSD_NEO_DMR_T3_CC_FREQ");

    setenv("DSD_NEO_DMR_T3_STEP_HZ", "12500junk", 1);
    setenv("DSD_NEO_DMR_T3_CC_FREQ", "851.0junk", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->dmr_t3_step_hz_is_set, 0, 1274, "dmr_t3_step_hz_is_set trailing junk");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->dmr_t3_cc_freq_is_set, 0, 1275, "dmr_t3_cc_freq_is_set trailing junk");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_DMR_T3_STEP_HZ");
    unsetenv("DSD_NEO_DMR_T3_CC_FREQ");

    /* The control channel is a trunk frequency, so it must fit 1..2147483647 Hz (DSD_TRUNK_FREQ_MAX_HZ) on every
     * platform, in Hz or in MHz (values under 1e5). One past it is not set; MHz still converts, and the ceiling itself
     * is kept. */
    struct t3_cc_freq_case {
        const char* text;
        int is_set;
        long hz;
    };

    static const t3_cc_freq_case kT3CcFreqCases[] = {
        {"3000", 0, 0L},                /* 3 GHz in MHz */
        {"5000000000", 0, 0L},          /* 5 GHz in Hz, which a 64-bit long holds */
        {"2147483648", 0, 0L},          /* one past the ceiling */
        {"2147483647", 1, 2147483647L}, /* the ceiling itself */
        {"851.0125", 1, 851012500L},
    };
    int code = 1276;
    for (const t3_cc_freq_case& tc : kT3CcFreqCases) {
        setenv("DSD_NEO_DMR_T3_CC_FREQ", tc.text, 1);
        dsd_neo_config_init();
        cfg = dsd_neo_get_config();
        char name[96];
        DSD_SNPRINTF(name, sizeof name, "dmr_t3_cc_freq_is_set for \"%s\"", tc.text);
        rc = expect_int_eq(cfg->dmr_t3_cc_freq_is_set, tc.is_set, code, name);
        if (rc != 0) {
            return rc;
        }
        DSD_SNPRINTF(name, sizeof name, "dmr_t3_cc_freq_hz for \"%s\"", tc.text);
        rc = expect_long_eq(cfg->dmr_t3_cc_freq_hz, tc.hz, code + 1, name);
        if (rc != 0) {
            return rc;
        }
        code += 2;
    }
    unsetenv("DSD_NEO_DMR_T3_CC_FREQ");
    return 0;
}

static int
test_tcp_misc_env(void) {
    /*
     * TCP and rigctl settings cover buffer sizes, wait modes, timeout counts,
     * and prebuffer timing. Valid settings are asserted first, then low boundary
     * values confirm parser rejection and default preservation.
     */
    setenv("DSD_NEO_TCP_BUFSZ", "8192", 1);
    setenv("DSD_NEO_TCP_WAITALL", "1", 1);
    setenv("DSD_NEO_TCP_STATS", "1", 1);
    setenv("DSD_NEO_TCP_MAX_TIMEOUTS", "7", 1);
    setenv("DSD_NEO_RIGCTL_RCVTIMEO", "2500", 1);
    setenv("DSD_NEO_TCP_PREBUF_MS", "500", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1300, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_bufsz_is_set, 1, 1301, "tcp_bufsz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_bufsz_bytes, 8192, 1302, "tcp_bufsz_bytes");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_waitall_is_set, 1, 1303, "tcp_waitall_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_waitall_enable, 1, 1304, "tcp_waitall_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_stats_is_set, 1, 1305, "tcp_stats_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_stats_enable, 1, 1306, "tcp_stats_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_max_timeouts_is_set, 1, 1307, "tcp_max_timeouts_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_max_timeouts, 7, 1308, "tcp_max_timeouts");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rigctl_rcvtimeo_is_set, 1, 1309, "rigctl_rcvtimeo_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rigctl_rcvtimeo_ms, 2500, 1310, "rigctl_rcvtimeo_ms");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_prebuf_ms_is_set, 1, 1311, "tcp_prebuf_ms_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_prebuf_ms, 500, 1312, "tcp_prebuf_ms");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCP_BUFSZ");
    unsetenv("DSD_NEO_TCP_WAITALL");
    unsetenv("DSD_NEO_TCP_STATS");
    unsetenv("DSD_NEO_TCP_MAX_TIMEOUTS");
    unsetenv("DSD_NEO_RIGCTL_RCVTIMEO");
    unsetenv("DSD_NEO_TCP_PREBUF_MS");

    setenv("DSD_NEO_TCP_BUFSZ", "4096", 1);
    setenv("DSD_NEO_TCP_MAX_TIMEOUTS", "0", 1);
    setenv("DSD_NEO_RIGCTL_RCVTIMEO", "99", 1);
    setenv("DSD_NEO_TCP_PREBUF_MS", "4", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_bufsz_is_set, 0, 1320, "tcp_bufsz_is_set (4096)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_max_timeouts_is_set, 0, 1321, "tcp_max_timeouts_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_max_timeouts, 3, 1322, "tcp_max_timeouts default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rigctl_rcvtimeo_is_set, 0, 1323, "rigctl_rcvtimeo_is_set (99)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rigctl_rcvtimeo_ms, 1500, 1324, "rigctl_rcvtimeo_ms default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_prebuf_ms_is_set, 0, 1325, "tcp_prebuf_ms_is_set (4)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tcp_prebuf_ms, 1000, 1326, "tcp_prebuf_ms default");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCP_BUFSZ");
    unsetenv("DSD_NEO_TCP_MAX_TIMEOUTS");
    unsetenv("DSD_NEO_RIGCTL_RCVTIMEO");
    unsetenv("DSD_NEO_TCP_PREBUF_MS");

    setenv("DSD_NEO_TCP_BUFSZ", "8192junk", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tcp_bufsz_is_set, 0, 1327, "tcp_bufsz_is_set trailing junk");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_TCP_BUFSZ");
    return 0;
}

/* "on" and "off" share a first letter, so the env switches must read them as whole words: DSD_NEO_RTL_AGC=off used to
   leave the AGC on and DSD_NEO_TUNER_AUTOGAIN=on left autogain off. Older single-letter spellings keep working. */
static int
test_env_on_off_words(void) {
    static const struct {
        const char* value;
        int enabled;
    } k_cases[] = {
        {"off", 0},  {"OFF", 0},   {"on", 1}, {"On", 1}, {"yes", 1}, {"no", 0},
        {"true", 1}, {"false", 0}, {"1", 1},  {"0", 0},  {"y", 1},   {"f", 0},
    };

    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        unset_all_runtime_env();
        setenv("DSD_NEO_RTL_AGC", k_cases[i].value, 1);
        setenv("DSD_NEO_TUNER_AUTOGAIN", k_cases[i].value, 1);
        dsd_neo_config_init();
        const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
        int rc = expect(cfg != NULL, 1500, "cfg NULL");
        if (rc != 0) {
            return rc;
        }
        rc = expect_int_eq(cfg->rtl_agc_enable, k_cases[i].enabled, 1501, k_cases[i].value);
        if (rc != 0) {
            return rc;
        }
        rc = expect_int_eq(cfg->tuner_autogain_enable, k_cases[i].enabled, 1502, k_cases[i].value);
        if (rc != 0) {
            return rc;
        }
    }
    unset_all_runtime_env();
    return 0;
}

static int
test_rtl_misc_env(void) {
    setenv("DSD_NEO_RTL_AGC", "0", 1);
    setenv("DSD_NEO_RTL_OFFSET_TUNING", "0", 1);
    setenv("DSD_NEO_RTL_XTAL_HZ", "28800000", 1);
    setenv("DSD_NEO_TUNER_XTAL_HZ", "28800001", 1);
    setenv("DSD_NEO_RTL_TESTMODE", "1", 1);
    setenv("DSD_NEO_RTL_IF_GAINS", "20,30", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1350, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_agc_is_set, 1, 1351, "rtl_agc_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_agc_enable, 0, 1352, "rtl_agc_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_offset_tuning_is_set, 1, 1353, "rtl_offset_tuning_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_offset_tuning_enable, 0, 1354, "rtl_offset_tuning_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_xtal_hz_is_set, 1, 1355, "rtl_xtal_hz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_xtal_hz, 28800000, 1356, "rtl_xtal_hz");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_xtal_hz_is_set, 1, 1357, "tuner_xtal_hz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_xtal_hz, 28800001, 1358, "tuner_xtal_hz");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_testmode_is_set, 1, 1359, "rtl_testmode_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_testmode_enable, 1, 1360, "rtl_testmode_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_if_gains_is_set, 1, 1361, "rtl_if_gains_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_str_eq(cfg->rtl_if_gains, "20,30", 1362, "rtl_if_gains");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_RTL_AGC");
    unsetenv("DSD_NEO_RTL_OFFSET_TUNING");
    unsetenv("DSD_NEO_RTL_XTAL_HZ");
    unsetenv("DSD_NEO_TUNER_XTAL_HZ");
    unsetenv("DSD_NEO_RTL_TESTMODE");
    unsetenv("DSD_NEO_RTL_IF_GAINS");

    setenv("DSD_NEO_RTL_XTAL_HZ", "0", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_xtal_hz_is_set, 0, 1370, "rtl_xtal_hz_is_set (0)");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_RTL_XTAL_HZ");
    return 0;
}

static int
test_rtl_verify_env(void) {
    unsetenv("DSD_NEO_RTL_VERIFY");
    unsetenv("DSD_NEO_RTL_VERIFY_ATTEMPTS");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1380, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_is_set, 0, 1381, "rtl_verify_is_set default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_enable, 1, 1382, "rtl_verify_enable default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_attempts_is_set, 0, 1383, "rtl_verify_attempts_is_set default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_attempts, 10, 1384, "rtl_verify_attempts default");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RTL_VERIFY", "0", 1);
    setenv("DSD_NEO_RTL_VERIFY_ATTEMPTS", "4", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_verify_is_set, 1, 1385, "rtl_verify_is_set disabled");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_enable, 0, 1386, "rtl_verify_enable disabled");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_attempts_is_set, 1, 1387, "rtl_verify_attempts_is_set 4");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_attempts, 4, 1388, "rtl_verify_attempts 4");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RTL_VERIFY_ATTEMPTS", "11", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->rtl_verify_attempts_is_set, 0, 1389, "rtl_verify_attempts_is_set 11");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->rtl_verify_attempts, 10, 1390, "rtl_verify_attempts invalid defaults");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_RTL_VERIFY");
    unsetenv("DSD_NEO_RTL_VERIFY_ATTEMPTS");
    return 0;
}

static int
test_tuner_autogain_env(void) {
    /*
     * Tuner auto-gain has an enable bit plus timing, seed, SNR, ratio, and step
     * thresholds. The valid pass verifies every field; the second pass probes
     * lower-bound rejection for the range-limited controls.
     */
    setenv("DSD_NEO_TUNER_AUTOGAIN", "1", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_PROBE_MS", "5000", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_SEED_DB", "20.0", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_SPEC_SNR_DB", "5.0", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO", "0.5", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB", "2.0", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_UP_PERSIST", "3", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1400, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_is_set, 1, 1401, "tuner_autogain_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_enable, 1, 1402, "tuner_autogain_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_probe_ms_is_set, 1, 1403, "tuner_autogain_probe_ms_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_probe_ms, 5000, 1404, "tuner_autogain_probe_ms");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_seed_db_is_set, 1, 1405, "tuner_autogain_seed_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_seed_db, 20.0, 1e-9, 1406, "tuner_autogain_seed_db");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_spec_snr_db_is_set, 1, 1407, "tuner_autogain_spec_snr_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_spec_snr_db, 5.0, 1e-9, 1408, "tuner_autogain_spec_snr_db");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_inband_ratio_is_set, 1, 1409, "tuner_autogain_inband_ratio_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_inband_ratio, 0.5, 1e-9, 1410, "tuner_autogain_inband_ratio");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_up_step_db_is_set, 1, 1411, "tuner_autogain_up_step_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_up_step_db, 2.0, 1e-9, 1412, "tuner_autogain_up_step_db");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_up_persist_is_set, 1, 1413, "tuner_autogain_up_persist_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_up_persist, 3, 1414, "tuner_autogain_up_persist");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TUNER_AUTOGAIN");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_PROBE_MS");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_SEED_DB");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_SPEC_SNR_DB");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_UP_PERSIST");

    setenv("DSD_NEO_TUNER_AUTOGAIN_PROBE_MS", "-1", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO", "0.05", 1);
    setenv("DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB", "0.5", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->tuner_autogain_probe_ms_is_set, 0, 1420, "tuner_autogain_probe_ms_is_set (-1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_probe_ms, 3000, 1421, "tuner_autogain_probe_ms default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_inband_ratio_is_set, 0, 1422, "tuner_autogain_inband_ratio_is_set (0.05)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_inband_ratio, 0.60, 1e-9, 1423, "tuner_autogain_inband_ratio default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->tuner_autogain_up_step_db_is_set, 0, 1424, "tuner_autogain_up_step_db_is_set (0.5)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->tuner_autogain_up_step_db, 3.0, 1e-9, 1425, "tuner_autogain_up_step_db default");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TUNER_AUTOGAIN_PROBE_MS");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO");
    unsetenv("DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB");
    return 0;
}

static int
test_auto_ppm_env(void) {
    /*
     * Auto-PPM env parsing spans an enable flag, signal/power thresholds, zero-lock
     * limits, and freeze behavior. This test reloads config snapshots for accepted
     * values, range rejections, and malformed numeric input so the parser keeps
     * rejecting unsafe values while preserving documented defaults.
     */
    setenv("DSD_NEO_AUTO_PPM", "1", 1);
    setenv("DSD_NEO_AUTO_PPM_SNR_DB", "10.0", 1);
    setenv("DSD_NEO_AUTO_PPM_PWR_DB", "-50.0", 1);
    setenv("DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", "1.0", 1);
    setenv("DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "100", 1);
    setenv("DSD_NEO_AUTO_PPM_FREEZE", "0", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1450, "cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_is_set, 1, 1451, "auto_ppm_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_enable, 1, 1452, "auto_ppm_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_snr_db_is_set, 1, 1453, "auto_ppm_snr_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->auto_ppm_snr_db, 10.0, 1e-9, 1454, "auto_ppm_snr_db");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_pwr_db_is_set, 1, 1455, "auto_ppm_pwr_db_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->auto_ppm_pwr_db, -50.0, 1e-9, 1456, "auto_ppm_pwr_db");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_zerolock_ppm_is_set, 1, 1457, "auto_ppm_zerolock_ppm_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->auto_ppm_zerolock_ppm, 1.0, 1e-9, 1458, "auto_ppm_zerolock_ppm");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_zerolock_hz_is_set, 1, 1459, "auto_ppm_zerolock_hz_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_zerolock_hz, 100, 1460, "auto_ppm_zerolock_hz");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_freeze_is_set, 1, 1461, "auto_ppm_freeze_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_freeze_enable, 0, 1462, "auto_ppm_freeze_enable");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_AUTO_PPM");
    unsetenv("DSD_NEO_AUTO_PPM_SNR_DB");
    unsetenv("DSD_NEO_AUTO_PPM_PWR_DB");
    unsetenv("DSD_NEO_AUTO_PPM_ZEROLOCK_PPM");
    unsetenv("DSD_NEO_AUTO_PPM_ZEROLOCK_HZ");
    unsetenv("DSD_NEO_AUTO_PPM_FREEZE");

    setenv("DSD_NEO_AUTO_PPM_PWR_DB", "1.0", 1);
    setenv("DSD_NEO_AUTO_PPM_ZEROLOCK_HZ", "9", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->auto_ppm_pwr_db_is_set, 0, 1470, "auto_ppm_pwr_db_is_set (1.0)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->auto_ppm_pwr_db, -80.0, 1e-9, 1471, "auto_ppm_pwr_db default");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_zerolock_hz_is_set, 0, 1472, "auto_ppm_zerolock_hz_is_set (9)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->auto_ppm_zerolock_hz, 60, 1473, "auto_ppm_zerolock_hz default");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_AUTO_PPM_PWR_DB");
    unsetenv("DSD_NEO_AUTO_PPM_ZEROLOCK_HZ");

    setenv("DSD_NEO_AUTO_PPM_PWR_DB", "-20junk", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->auto_ppm_pwr_db_is_set, 0, 1474, "auto_ppm_pwr_db_is_set trailing junk");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_AUTO_PPM_PWR_DB");
    return 0;
}

static int
test_dsp_misc_env(void) {
    /*
     * This covers DSP and demodulator environment knobs that interact during RTL
     * startup: resampling, CQPSK timing recovery, audio filters, retune
     * handling, squelch, IQ DC, and channel LPF.
     * Values are loaded in one config snapshot to catch field overlap in the
     * runtime parser. The invalid-value section later reloads a fresh snapshot so
     * each rejected knob can be checked against its documented default.
     */
    setenv("DSD_NEO_RESAMP", "96000", 1);
    setenv("DSD_NEO_TED_GAIN", "0.06", 1);
    setenv("DSD_NEO_DEEMPH", "75", 1);
    setenv("DSD_NEO_AUDIO_LPF", "5000", 1);
    setenv("DSD_NEO_DISABLE_FS4_SHIFT", "1", 1);
    setenv("DSD_NEO_OUTPUT_CLEAR_ON_RETUNE", "1", 1);
    setenv("DSD_NEO_RETUNE_DRAIN_MS", "100", 1);
    setenv("DSD_NEO_RETUNE_MUTE_MS", "180", 1);
    setenv("DSD_NEO_WINDOW_FREEZE", "1", 1);
    setenv("DSD_NEO_PDU_JSON", "1", 1);
    setenv("DSD_NEO_SNR_SQL_DB", "15", 1);
    setenv("DSD_NEO_IQ_DC_BLOCK", "1", 1);
    setenv("DSD_NEO_IQ_DC_SHIFT", "13", 1);
    setenv("DSD_NEO_CHANNEL_LPF", "1", 1);
    dsd_neo_config_init();

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1500, "cfg NULL");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->resamp_is_set, 1, 1505, "resamp_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->resamp_disable, 0, 1506, "resamp_disable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->resamp_target_hz, 96000, 1507, "resamp_target_hz");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->ted_gain_is_set, 1, 1532, "ted_gain_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_double_close(cfg->ted_gain, 0.06, 1e-6, 1533, "ted_gain");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->deemph_is_set, 1, 1550, "deemph_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->deemph_mode, DSD_NEO_DEEMPH_75, 1551, "deemph_mode");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->audio_lpf_is_set, 1, 1560, "audio_lpf_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->audio_lpf_disable, 0, 1561, "audio_lpf_disable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->audio_lpf_cutoff_hz, 5000, 1562, "audio_lpf_cutoff_hz");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->fs4_shift_disable_is_set, 1, 1580, "fs4_shift_disable_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->fs4_shift_disable, 1, 1581, "fs4_shift_disable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->output_clear_on_retune_is_set, 1, 1582, "output_clear_on_retune_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->output_clear_on_retune, 1, 1583, "output_clear_on_retune");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->retune_drain_ms_is_set, 1, 1584, "retune_drain_ms_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->retune_drain_ms, 100, 1585, "retune_drain_ms");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->retune_mute_ms_is_set, 1, 1586, "retune_mute_ms_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->retune_mute_ms, 180, 1587, "retune_mute_ms");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->window_freeze_is_set, 1, 1590, "window_freeze_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->window_freeze, 1, 1591, "window_freeze");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->pdu_json_is_set, 1, 1592, "pdu_json_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->pdu_json_enable, 1, 1593, "pdu_json_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->snr_sql_is_set, 1, 1594, "snr_sql_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->snr_sql_db, 15, 1595, "snr_sql_db");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->iq_dc_block_is_set, 1, 1620, "iq_dc_block_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->iq_dc_block_enable, 1, 1621, "iq_dc_block_enable");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->iq_dc_shift_is_set, 1, 1622, "iq_dc_shift_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->iq_dc_shift, 13, 1623, "iq_dc_shift");
    if (rc != 0) {
        return rc;
    }

    rc = expect_int_eq(cfg->channel_lpf_is_set, 1, 1630, "channel_lpf_is_set");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->channel_lpf_enable, 1, 1631, "channel_lpf_enable");
    if (rc != 0) {
        return rc;
    }

    /*
     * Clear the accepted knobs before probing invalid values.
     * Each second-pass assertion should see parser defaults, not leftovers from
     * the valid snapshot above.
     */
    unsetenv("DSD_NEO_RESAMP");
    unsetenv("DSD_NEO_TED_GAIN");
    unsetenv("DSD_NEO_DEEMPH");
    unsetenv("DSD_NEO_AUDIO_LPF");
    unsetenv("DSD_NEO_DISABLE_FS4_SHIFT");
    unsetenv("DSD_NEO_OUTPUT_CLEAR_ON_RETUNE");
    unsetenv("DSD_NEO_RETUNE_DRAIN_MS");
    unsetenv("DSD_NEO_RETUNE_MUTE_MS");
    unsetenv("DSD_NEO_WINDOW_FREEZE");
    unsetenv("DSD_NEO_PDU_JSON");
    unsetenv("DSD_NEO_SNR_SQL_DB");
    unsetenv("DSD_NEO_IQ_DC_BLOCK");
    unsetenv("DSD_NEO_IQ_DC_SHIFT");
    unsetenv("DSD_NEO_CHANNEL_LPF");

    /*
     * Re-read a fresh snapshot with boundary and malformed values.
     * The expected result for these cases is either a disabled override or the
     * documented default value in the runtime config.
     */
    /* Under the lowest cutoff the filter runs: the one it runs. */
    setenv("DSD_NEO_AUDIO_LPF", "50", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->audio_lpf_cutoff_hz, 100, 1654, "audio_lpf_cutoff_hz (50)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_RESAMP", "off", 1);
    setenv("DSD_NEO_AUDIO_LPF", "off", 1);
    dsd_neo_config_init();
    cfg = dsd_neo_get_config();
    rc = expect_int_eq(cfg->resamp_is_set, 1, 1650, "resamp_is_set (off)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->resamp_disable, 1, 1651, "resamp_disable (off)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->audio_lpf_is_set, 1, 1652, "audio_lpf_is_set (off)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(cfg->audio_lpf_disable, 1, 1653, "audio_lpf_disable (off)");
    if (rc != 0) {
        return rc;
    }
    unsetenv("DSD_NEO_RESAMP");
    unsetenv("DSD_NEO_AUDIO_LPF");

    return 0;
}

struct cfg_ptr_thread_ctx { // NOLINT(misc-use-internal-linkage)
    const dsdneoRuntimeConfig* cfg;
};

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    cfg_ptr_thread_fn(void* arg) {
    struct cfg_ptr_thread_ctx* ctx = (struct cfg_ptr_thread_ctx*)arg;
    if (ctx) {
        ctx->cfg = dsd_neo_get_config();
    }
    DSD_THREAD_RETURN;
}

/* Issue #669 B11: DSD_NEO_TED_GAIN takes the range the setter allows (0.01..0.5, rtl_stream_set_ted_gain()), so a
   startup value can neither freeze the CQPSK timing loop (0, or text that does not parse, which read as 0) nor drive it
   past what any control could set (10, nan). Values inside the range are applied exactly as before. */
static int
test_ted_gain_env_range(void) {
    static const struct {
        const char* value;
        int is_set;
        double gain;
    } cases[] = {
        {"0.025", 1, 0.025}, {"0.3", 1, 0.3},  {"0.5", 1, 0.5},  {"0.01", 1, 0.01},
        {"10", 1, 0.5},      {"0.6", 1, 0.5},  {"0", 1, 0.01},   {"-0.2", 1, 0.01},
        {"abc", 0, 0.05},    {"nan", 0, 0.05}, {"inf", 0, 0.05}, {"1e400", 0, 0.05},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        setenv("DSD_NEO_TED_GAIN", cases[i].value, 1);
        dsd_neo_config_init();
        const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
        if (!cfg || cfg->ted_gain_is_set != cases[i].is_set || std::fabs(cfg->ted_gain - cases[i].gain) > 1e-6) {
            DSD_FPRINTF(stderr, "DSD_NEO_TED_GAIN=%s: is_set %d gain %.6f, want %d %.6f\n", cases[i].value,
                        cfg ? cfg->ted_gain_is_set : -1, cfg ? (double)cfg->ted_gain : -1.0, cases[i].is_set,
                        cases[i].gain);
            rc = 1;
        }
    }
    unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();
    return rc;
}

static int
test_config_pointer_process_stable(void) {
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int rc = expect(cfg != NULL, 1660, "cfg NULL");
    if (rc != 0) {
        return rc;
    }

    struct cfg_ptr_thread_ctx ctx;
    ctx.cfg = NULL;
    dsd_thread_t thread;
    rc = expect_int_eq(dsd_thread_create(&thread, cfg_ptr_thread_fn, &ctx), 0, 1661, "thread create");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(dsd_thread_join(thread), 0, 1662, "thread join");
    if (rc != 0) {
        return rc;
    }
    rc = expect(ctx.cfg != NULL, 1663, "thread cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect(ctx.cfg == cfg, 1664, "config pointer should be process-stable");
    if (rc != 0) {
        return rc;
    }

    return 0;
}

static int
test_config_snapshot_republish_reuse(void) {
    unset_all_runtime_env();
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* base = dsd_neo_get_config();
    int rc = expect(base != NULL, 1670, "base cfg NULL");
    if (rc != 0) {
        return rc;
    }

    dsd_neo_config_init();
    const dsdneoRuntimeConfig* base_repeat = dsd_neo_get_config();
    rc = expect(base_repeat == base, 1671, "identical reparse should reuse snapshot");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CHANNEL_LPF", "1", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* lpf1 = dsd_neo_get_config();
    rc = expect(lpf1 != NULL, 1672, "lpf1 cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect(lpf1 != base, 1673, "changed env should publish new snapshot");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(lpf1->channel_lpf_is_set, 1, 1674, "channel_lpf_is_set (1)");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(lpf1->channel_lpf_enable, 1, 1675, "channel_lpf_enable (1)");
    if (rc != 0) {
        return rc;
    }

    dsd_neo_config_init();
    const dsdneoRuntimeConfig* lpf1_repeat = dsd_neo_get_config();
    rc = expect(lpf1_repeat == lpf1, 1676, "repeat parse should reuse channel_lpf=1 snapshot");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CHANNEL_LPF", "0", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* lpf0 = dsd_neo_get_config();
    rc = expect(lpf0 != lpf1, 1677, "channel_lpf=0 should publish distinct snapshot");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(lpf0->channel_lpf_enable, 0, 1678, "channel_lpf_enable (0)");
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_CHANNEL_LPF", "1", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* lpf1_again = dsd_neo_get_config();
    rc = expect(lpf1_again == lpf1, 1679, "reused prior channel_lpf=1 snapshot");
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_CHANNEL_LPF");
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* base_again = dsd_neo_get_config();
    rc = expect(base_again == base, 1680, "reused prior default snapshot");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(base_again->channel_lpf_is_set, 0, 1681, "channel_lpf_is_set (unset)");
    if (rc != 0) {
        return rc;
    }

    return 0;
}

/* A variable set to "nan" is refused like any unusable value (issue #1037 D8): unset, the default kept, and the
   snapshot it gives is the default one, reused on every publication, also after a finite setting in between. */
static int
test_config_snapshot_republish_reuse_with_nan(void) {
    unset_all_runtime_env();
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* base = dsd_neo_get_config();

    setenv("DSD_NEO_DMR_HANGTIME", "nan", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* nan_cfg = dsd_neo_get_config();
    int rc = expect(nan_cfg != NULL, 1682, "nan cfg NULL");
    if (rc != 0) {
        return rc;
    }
    rc = expect_int_eq(nan_cfg->dmr_hangtime_is_set, 0, 1683, "dmr_hangtime_is_set (nan)");
    rc |= expect_double_close(nan_cfg->dmr_hangtime_s, 2.0, 1e-12, 1684, "dmr_hangtime_s (nan: the default)");
    rc |= expect(nan_cfg == base, 1685, "a refused nan publishes the default snapshot again");
    if (rc != 0) {
        return rc;
    }

    dsd_neo_config_init();
    rc = expect(dsd_neo_get_config() == nan_cfg, 1686, "nan-valued config should reuse snapshot");

    setenv("DSD_NEO_DMR_HANGTIME", "3.5", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* finite = dsd_neo_get_config();
    rc |= expect(finite != base && finite->dmr_hangtime_is_set, 1687, "a finite hangtime gets its own snapshot");

    setenv("DSD_NEO_DMR_HANGTIME", "nan", 1);
    dsd_neo_config_init();
    rc |= expect(dsd_neo_get_config() == base, 1688, "nan after a finite value reuses the default snapshot");

    unsetenv("DSD_NEO_DMR_HANGTIME");
    return rc;
}

/* The tolerance helper itself: a NaN never compares within a tolerance (B22). */
static int
test_tolerance_helper_refuses_nan(void) {
    const double nan_value = std::nan("");
    int rc = 0;
    if (expect_double_close(nan_value, 1.0, 1e9, 1, "nan actual (expected to fail)") == 0
        || expect_double_close(1.0, nan_value, 1e9, 1, "nan expected (expected to fail)") == 0) {
        DSD_FPRINTF(stderr, "FAIL(1689): the tolerance helper passed a NaN\n");
        rc = 1689;
    }
    rc |= expect_double_close(1.0, 1.0 + 1e-13, 1e-12, 1690, "finite within tolerance");
    return rc;
}

/* Issue #1037 D8 (B18): every environment double refuses a non-finite value: unset, the default kept. The range
   readers already refused infinities with their ordered range test; NaN passed it. */
static int
test_env_doubles_refuse_non_finite(void) {
    static const struct {
        const char* name;
        int dsdneoRuntimeConfig::* is_set;
        double dsdneoRuntimeConfig::* value;
        double fallback;
    } knobs[] = {
        {"DSD_NEO_DMR_HANGTIME", &dsdneoRuntimeConfig::dmr_hangtime_is_set, &dsdneoRuntimeConfig::dmr_hangtime_s, 2.0},
        {"DSD_NEO_DMR_GRANT_TIMEOUT", &dsdneoRuntimeConfig::dmr_grant_timeout_is_set,
         &dsdneoRuntimeConfig::dmr_grant_timeout_s, 4.0},
        {"DSD_NEO_P25_HANGTIME", &dsdneoRuntimeConfig::p25_hangtime_is_set, &dsdneoRuntimeConfig::p25_hangtime_s, 2.0},
        {"DSD_NEO_P25_GRANT_TIMEOUT", &dsdneoRuntimeConfig::p25_grant_timeout_is_set,
         &dsdneoRuntimeConfig::p25_grant_timeout_s, 3.0},
        {"DSD_NEO_P25_CC_GRACE", &dsdneoRuntimeConfig::p25_cc_grace_is_set, &dsdneoRuntimeConfig::p25_cc_grace_s, 5.0},
        {"DSD_NEO_P25_VC_GRACE", &dsdneoRuntimeConfig::p25_vc_grace_is_set, &dsdneoRuntimeConfig::p25_vc_grace_s, 0.75},
        {"DSD_NEO_P25_MAC_HOLD", &dsdneoRuntimeConfig::p25_mac_hold_is_set, &dsdneoRuntimeConfig::p25_mac_hold_s, 0.75},
        {"DSD_NEO_P25_VOICE_HOLD", &dsdneoRuntimeConfig::p25_voice_hold_is_set, &dsdneoRuntimeConfig::p25_voice_hold_s,
         0.75},
        {"DSD_NEO_P25_MIN_FOLLOW_DWELL", &dsdneoRuntimeConfig::p25_min_follow_dwell_is_set,
         &dsdneoRuntimeConfig::p25_min_follow_dwell_s, 0.0},
        {"DSD_NEO_P25_GRANT_VOICE_TO", &dsdneoRuntimeConfig::p25_grant_voice_to_is_set,
         &dsdneoRuntimeConfig::p25_grant_voice_to_s, 0.0},
        {"DSD_NEO_P25_FORCE_RELEASE_EXTRA", &dsdneoRuntimeConfig::p25_force_release_extra_is_set,
         &dsdneoRuntimeConfig::p25_force_release_extra_s, 0.0},
        {"DSD_NEO_P25_FORCE_RELEASE_MARGIN", &dsdneoRuntimeConfig::p25_force_release_margin_is_set,
         &dsdneoRuntimeConfig::p25_force_release_margin_s, 0.0},
        {"DSD_NEO_P25P1_ERR_HOLD_PCT", &dsdneoRuntimeConfig::p25p1_err_hold_pct_is_set,
         &dsdneoRuntimeConfig::p25p1_err_hold_pct, 0.0},
        {"DSD_NEO_P25P1_ERR_HOLD_S", &dsdneoRuntimeConfig::p25p1_err_hold_s_is_set,
         &dsdneoRuntimeConfig::p25p1_err_hold_s, 0.0},
        {"DSD_NEO_INPUT_WARN_DB", &dsdneoRuntimeConfig::input_warn_db_is_set, &dsdneoRuntimeConfig::input_warn_db,
         -40.0},
        {"DSD_NEO_TUNER_AUTOGAIN_SEED_DB", &dsdneoRuntimeConfig::tuner_autogain_seed_db_is_set,
         &dsdneoRuntimeConfig::tuner_autogain_seed_db, 30.0},
        {"DSD_NEO_TUNER_AUTOGAIN_SPEC_SNR_DB", &dsdneoRuntimeConfig::tuner_autogain_spec_snr_db_is_set,
         &dsdneoRuntimeConfig::tuner_autogain_spec_snr_db, 6.0},
        {"DSD_NEO_TUNER_AUTOGAIN_INBAND_RATIO", &dsdneoRuntimeConfig::tuner_autogain_inband_ratio_is_set,
         &dsdneoRuntimeConfig::tuner_autogain_inband_ratio, 0.60},
        {"DSD_NEO_TUNER_AUTOGAIN_UP_STEP_DB", &dsdneoRuntimeConfig::tuner_autogain_up_step_db_is_set,
         &dsdneoRuntimeConfig::tuner_autogain_up_step_db, 3.0},
        {"DSD_NEO_AUTO_PPM_SNR_DB", &dsdneoRuntimeConfig::auto_ppm_snr_db_is_set, &dsdneoRuntimeConfig::auto_ppm_snr_db,
         6.0},
        {"DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", &dsdneoRuntimeConfig::auto_ppm_zerolock_ppm_is_set,
         &dsdneoRuntimeConfig::auto_ppm_zerolock_ppm, 0.6},
    };

    static const char* const non_finite[] = {"nan", "NaN", "-nan", "inf", "-inf", "infinity"};
    int rc = 0;
    for (size_t k = 0; k < sizeof knobs / sizeof knobs[0]; k++) {
        for (size_t n = 0; n < sizeof non_finite / sizeof non_finite[0]; n++) {
            unset_all_runtime_env();
            setenv(knobs[k].name, non_finite[n], 1);
            dsd_neo_config_init();
            const dsdneoRuntimeConfig* c = dsd_neo_get_config();
            char what[96];
            DSD_SNPRINTF(what, sizeof what, "%s=%s", knobs[k].name, non_finite[n]);
            if (!c) {
                return expect(0, 1691, "config NULL");
            }
            rc |= expect_int_eq(c->*(knobs[k].is_set), 0, 1692, what);
            rc |= expect_double_close(c->*(knobs[k].value), knobs[k].fallback, 1e-12, 1693, what);
            unsetenv(knobs[k].name);
        }
    }

    /* The power floor takes any value at or below 0 dB, -inf no longer among them. */
    static const char* const pwr_refused[] = {"-inf", "nan", "inf", "-infinity"};
    for (size_t n = 0; n < sizeof pwr_refused / sizeof pwr_refused[0]; n++) {
        unset_all_runtime_env();
        setenv("DSD_NEO_AUTO_PPM_PWR_DB", pwr_refused[n], 1);
        dsd_neo_config_init();
        const dsdneoRuntimeConfig* c = dsd_neo_get_config();
        rc |= expect_int_eq(c->auto_ppm_pwr_db_is_set, 0, 1694, pwr_refused[n]);
        rc |= expect_double_close(c->auto_ppm_pwr_db, -80.0, 1e-12, 1695, pwr_refused[n]);
    }
    unset_all_runtime_env();
    setenv("DSD_NEO_AUTO_PPM_PWR_DB", "-120.5", 1);
    dsd_neo_config_init();
    rc |= expect_int_eq(dsd_neo_get_config()->auto_ppm_pwr_db_is_set, 1, 1696, "pwr -120.5 kept (control)");
    rc |= expect_double_close(dsd_neo_get_config()->auto_ppm_pwr_db, -120.5, 1e-12, 1697, "pwr -120.5 kept");
    unsetenv("DSD_NEO_AUTO_PPM_PWR_DB");
    return rc;
}

/* Issue #1037 D8 (B15): the talkgroup preemption dwell and cooldown are read with the other environment doubles. They
   keep strtod's syntax (2.5e3, 1.5) and have no ceiling; a negative, non-finite or trailing-text value falls back to
   the default as "junk" always did. */
static int
test_tg_preempt_env(void) {
    static const struct {
        const char* text;
        int is_set;
        double ms;
    } cases[] = {
        {"0", 1, 0.0},     {"500", 1, 500.0},   {"2.5e3", 1, 2500.0},
        {"1.5", 1, 1.5},   {"1e3", 1, 1000.0},  {"86400001", 1, 86400001.0},
        {"junk", 0, -1.0}, {"10junk", 0, -1.0}, {"-1", 0, -1.0},
        {"nan", 0, -1.0},  {"inf", 0, -1.0},    {"-inf", 0, -1.0},
        {"", 0, -1.0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int which = 0; which < 2; which++) {
            unset_all_runtime_env();
            const char* name = which == 0 ? "DSD_NEO_TG_PREEMPT_MIN_DWELL_MS" : "DSD_NEO_TG_PREEMPT_COOLDOWN_MS";
            setenv(name, cases[i].text, 1);
            dsd_neo_config_init();
            const dsdneoRuntimeConfig* c = dsd_neo_get_config();
            const int is_set = which == 0 ? c->tg_preempt_min_dwell_ms_is_set : c->tg_preempt_cooldown_ms_is_set;
            const double ms = which == 0 ? c->tg_preempt_min_dwell_ms : c->tg_preempt_cooldown_ms;
            const double fallback = which == 0 ? 750.0 : 1000.0;
            char what[96];
            DSD_SNPRINTF(what, sizeof what, "%s=%s", name, cases[i].text);
            rc |= expect_int_eq(is_set, cases[i].is_set, 1698, what);
            rc |= expect_double_close(ms, cases[i].is_set ? cases[i].ms : fallback, 1e-9, 1699, what);
            unsetenv(name);
        }
    }
    return rc;
}

/* Gate r3: a subnormal environment value is refused like the command line's, by its bits, so x86's
   denormals-are-zero during the refresh cannot change the verdict: with it, -0x1p-1074 compared as zero and passed
   the preemption readers' "0 or more", and a positive subnormal passed every range that starts at 0. */
static int
test_env_subnormals_refused_under_daz(void) {
    static const char* const names[] = {"DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "DSD_NEO_TG_PREEMPT_COOLDOWN_MS",
                                        "DSD_NEO_P25_VC_GRACE", "DSD_NEO_AUTO_PPM_PWR_DB"};
    static const char* const values[] = {"-0x1p-1074", "-0x1p-1074", "0x1p-1074", "-0x1p-1074"};
    int rc = 0;
    for (int daz = 0; daz < 2; daz++) {
#if !DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        if (daz) {
            printf("RUNTIME_CONFIG_ENV: no MXCSR on this target; the denormals-are-zero rows are skipped\n");
            break;
        }
#endif
        unset_all_runtime_env();
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            setenv(names[i], values[i], 1);
        }
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        const unsigned int saved = _mm_getcsr();
        if (daz) {
            _mm_setcsr(saved | DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
        }
#endif
        dsd_neo_config_init();
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        _mm_setcsr(saved);
#endif
        const dsdneoRuntimeConfig* c = dsd_neo_get_config();
        const char* what = daz ? "subnormal refused (DAZ)" : "subnormal refused";
        rc |= expect_int_eq(c->tg_preempt_min_dwell_ms_is_set, 0, 1700, what);
        rc |= expect_int_eq(c->tg_preempt_cooldown_ms_is_set, 0, 1701, what);
        rc |= expect_int_eq(c->p25_vc_grace_is_set, 0, 1702, what);
        rc |= expect_int_eq(c->auto_ppm_pwr_db_is_set, 0, 1703, what);
    }
    unset_all_runtime_env();
    dsd_neo_config_init();
    return rc;
}

/* Gate r4: zero and a nonzero value are different settings, however small the value: a snapshot that set the P25
   error hold to 1e-20 (which enables it) was reused for a later session's 0 (which disables it), since the two are
   closer than DBL_EPSILON. Two sessions, 1e-20 then 0. */
/* Gate r10: an environment number is zero or normal by its bits: a subnormal DSD_NEO_TED_GAIN passed the finite check and
   was taken (clamped to 0.01); it is no setting, so the default stands. */
/* Gate r11: a DSD_NEO_RTL_IF_GAINS longer than the config holds is refused, never cut (a cut stage could read as
   another gain). */
static int
test_env_refusals_keep_defaults(void) {
    unset_all_runtime_env();
    std::string gains = "0:9.5";
    gains.append(1100U, '0');
    setenv("DSD_NEO_RTL_IF_GAINS", gains.c_str(), 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    int rc = expect(c != nullptr && !c->rtl_if_gains_is_set && c->rtl_if_gains_too_long && c->rtl_if_gains[0] == '\0',
                    1709, "an overlong DSD_NEO_RTL_IF_GAINS is refused, not cut");
    unset_all_runtime_env();
    dsd_neo_config_init();
    return rc;
}

/* DSD_NEO_COSTAS_BW and DSD_NEO_COSTAS_DAMPING are no longer read (issue #1060): the CQPSK Costas loop runs fixed
   parameters, so a value in either leaves the published configuration as it was, the same snapshot. */
static int
test_retired_costas_variables_are_not_read(void) {
    unset_all_runtime_env();
    /* unset_all_runtime_env() no longer lists them: clear any the shell set, so the baseline runs without them. */
    unsetenv("DSD_NEO_COSTAS_BW");
    unsetenv("DSD_NEO_COSTAS_DAMPING");
    int rc = expect(dsd_neo_config_init_checked() == 0, 1707, "baseline config publishes");
    const dsdneoRuntimeConfig* before = dsd_neo_get_config();
    setenv("DSD_NEO_COSTAS_BW", "0.02", 1);
    setenv("DSD_NEO_COSTAS_DAMPING", "0.3", 1);
    rc |= expect(dsd_neo_config_init_checked() == 0, 1708, "config with the retired variables publishes");
    rc |= expect(before != nullptr && dsd_neo_get_config() == before, 1708,
                 "the retired Costas variables leave the same snapshot active");
    unsetenv("DSD_NEO_COSTAS_BW");
    unsetenv("DSD_NEO_COSTAS_DAMPING");
    unset_all_runtime_env();
    dsd_neo_config_init();
    return rc;
}

static int
test_env_subnormal_is_no_setting(void) {
    unset_all_runtime_env();
    setenv("DSD_NEO_TED_GAIN", "0x1p-1074", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    int rc = expect(c != nullptr && !c->ted_gain_is_set, 1706, "a subnormal TED gain is no setting");
    unset_all_runtime_env();
    dsd_neo_config_init();
    return rc;
}

static int
test_snapshot_tells_zero_from_tiny(void) {
    unset_all_runtime_env();
    setenv("DSD_NEO_P25P1_ERR_HOLD_PCT", "1e-20", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* tiny = dsd_neo_get_config();
    setenv("DSD_NEO_P25P1_ERR_HOLD_PCT", "0", 1);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* zero = dsd_neo_get_config();
    int rc = expect(tiny != zero && zero->p25p1_err_hold_pct_is_set
                        && dsd_double_kind_of(zero->p25p1_err_hold_pct, nullptr) == DSD_DOUBLE_ZERO,
                    1704, "a 0 after 1e-20 is a snapshot of its own, holding 0");
    setenv("DSD_NEO_P25P1_ERR_HOLD_PCT", "1e-20", 1);
    dsd_neo_config_init();
    rc |= expect(dsd_neo_get_config() == tiny, 1705, "1e-20 again reuses its own snapshot");
    unset_all_runtime_env();
    dsd_neo_config_init();
    return rc;
}

int
main(void) {
    unset_all_runtime_env();

    /* Default: unset -> 300ms */
    unsetenv("DSD_NEO_TCPIN_BACKOFF_MS");
    dsd_neo_config_init();
    int rc = expect_backoff(0, 300, 10);
    if (rc != 0) {
        return rc;
    }

    /* In range -> accepted */
    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "1000", 1);
    dsd_neo_config_init();
    rc = expect_backoff(1, 1000, 20);
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "50", 1);
    dsd_neo_config_init();
    rc = expect_backoff(1, 50, 30);
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "5000", 1);
    dsd_neo_config_init();
    rc = expect_backoff(1, 5000, 40);
    if (rc != 0) {
        return rc;
    }

    /* Out of range -> ignored (default) */
    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "49", 1);
    dsd_neo_config_init();
    rc = expect_backoff(0, 300, 50);
    if (rc != 0) {
        return rc;
    }

    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "5001", 1);
    dsd_neo_config_init();
    rc = expect_backoff(0, 300, 60);
    if (rc != 0) {
        return rc;
    }

    /* Empty string -> treated as unset */
    setenv("DSD_NEO_TCPIN_BACKOFF_MS", "", 1);
    dsd_neo_config_init();
    rc = expect_backoff(0, 300, 70);
    if (rc != 0) {
        return rc;
    }

    unsetenv("DSD_NEO_TCPIN_BACKOFF_MS");

    rc = test_no_signal_handlers_republished();
    if (rc != 0) {
        return rc;
    }
    rc = test_tcp_rcvtimeo_ms();
    if (rc != 0) {
        return rc;
    }
    rc = test_tcp_rcvbuf_bytes();
    if (rc != 0) {
        return rc;
    }
    rc = test_tcp_autotune_enable();
    if (rc != 0) {
        return rc;
    }
    rc = test_rtl_direct_mode();
    if (rc != 0) {
        return rc;
    }
    rc = test_rtl_verify_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_tuner_bw_hz();
    if (rc != 0) {
        return rc;
    }
    rc = test_p25_watchdog_ms();
    if (rc != 0) {
        return rc;
    }
    rc = test_dmr_t3_heur_apply();
    if (rc != 0) {
        return rc;
    }
    rc = test_env_on_off_words();
    if (rc != 0) {
        return rc;
    }
    rc = test_cache_dir_default();
    if (rc != 0) {
        return rc;
    }
    rc = test_cache_dir_override();
    if (rc != 0) {
        return rc;
    }
    rc = test_config_path_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_cc_cache_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_rt_sched_affinity_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_bootstrap_debug_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_symbol_timing_debug_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_cqpsk_sync_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_compat_runtime_switches();
    if (rc != 0) {
        return rc;
    }
    rc = test_protocol_env_knobs();
    if (rc != 0) {
        return rc;
    }
    rc = test_dmr_t3_tools_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_p25_afc_status_gate_apply();
    if (rc != 0) {
        return rc;
    }
    rc = test_tcp_misc_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_rtl_misc_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_tuner_autogain_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_auto_ppm_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_dsp_misc_env();
    if (rc != 0) {
        return rc;
    }
    rc = test_ted_gain_env_range();
    if (rc != 0) {
        return rc;
    }
    rc = test_config_pointer_process_stable();
    if (rc != 0) {
        return rc;
    }
    rc = test_config_snapshot_republish_reuse();
    if (rc != 0) {
        return rc;
    }
    rc = test_config_snapshot_republish_reuse_with_nan();
    if (rc != 0) {
        return rc;
    }
    rc = test_tolerance_helper_refuses_nan();
    rc |= test_env_doubles_refuse_non_finite();
    rc |= test_tg_preempt_env();
    rc |= test_env_subnormals_refused_under_daz();
    rc |= test_snapshot_tells_zero_from_tiny();
    rc |= test_env_subnormal_is_no_setting();
    rc |= test_env_refusals_keep_defaults();
    rc |= test_retired_costas_variables_are_not_read();
    if (rc != 0) {
        return rc;
    }

    return 0;
}
