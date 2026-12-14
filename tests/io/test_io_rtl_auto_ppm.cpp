// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <cmath>
#include <cstdio>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>
#include <stdint.h>
#include "dsd-neo/core/safe_api.h"
#include "rtl_auto_ppm.h"
#include "rtl_ppm_request.h"
#include "rtl_stream_test_support.h"
#include "test_env.h"

using dsd::io::radio::rtl_auto_ppm_fsk_dc_est_to_cfo_hz;
using dsd::io::radio::rtl_auto_ppm_select_estimate;
using dsd::io::radio::RtlAutoPpmConfig;
using dsd::io::radio::RtlAutoPpmController;
using dsd::io::radio::RtlAutoPpmEstimate;
using dsd::io::radio::RtlAutoPpmInputs;
using dsd::io::radio::RtlAutoPpmSignalMetrics;
using dsd::io::radio::RtlAutoPpmSource;
using dsd::io::radio::RtlAutoPpmUpdate;

static RtlAutoPpmEstimate
select_estimate(const RtlAutoPpmSignalMetrics& metrics) {
    return rtl_auto_ppm_select_estimate(metrics);
}

static int
expect_true(const char* label, bool cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_int_eq(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

/* A NaN on either side is never close (issue #1037: `fabs(got - want) > tol` was false for one). This file keeps IEEE
   semantics (tests/CMakeLists.txt). */
static int
expect_double_close(const char* label, double got, double want, double tol) {
    if (!(std::fabs(got - want) <= tol)) {
        DSD_FPRINTF(stderr, "FAIL: %s got=%.6f want=%.6f tol=%.6f\n", label, got, want, tol);
        return 1;
    }
    return 0;
}

static RtlAutoPpmInputs
make_inputs(uint64_t now_ms, int current_ppm, uint32_t tuned_freq_hz, double est_ppm, RtlAutoPpmSource source) {
    RtlAutoPpmInputs inputs = {};
    inputs.now_ms = now_ms;
    inputs.enabled = 1;
    inputs.current_ppm = current_ppm;
    inputs.requested_ppm = current_ppm;
    inputs.tuned_freq_hz = tuned_freq_hz;
    inputs.signal_power_db = -40.0;
    inputs.gate_snr_db = 12.0;
    inputs.spec_snr_db = 10.0;
    inputs.estimate.source = source;
    inputs.estimate.error_hz = est_ppm * static_cast<double>(tuned_freq_hz) / 1.0e6;
    return inputs;
}

static dsd::io::radio::RtlPpmControllerRequestState
make_request_state(int pending, int ppm, uint32_t request_id) {
    dsd::io::radio::RtlPpmControllerRequestState state = {};
    state.pending = pending;
    state.ppm = ppm;
    state.request_id = request_id;
    return state;
}

/* NaN and infinity from their bit patterns, so the global fast-math option has no NAN or INFINITY literal to warn on. */
static double
nonfinite_double(uint64_t bits) {
    double value = 0.0;
    DSD_MEMCPY(&value, &bits, sizeof value);
    return value;
}

static const uint64_t kNonFiniteBits[] = {0x7ff8000000000000ULL, 0x7ff0000000000000ULL, 0xfff0000000000000ULL};

static int
test_select_estimate_rejects_nonfinite_cfo(void) {
    int rc = 0;
    for (uint64_t bits : kNonFiniteBits) {
        RtlAutoPpmSignalMetrics carrier = {};
        carrier.cqpsk_enable = 1;
        carrier.tracking_enable = 1;
        carrier.carrier_lock = 1;
        carrier.nco_cfo_hz = nonfinite_double(bits);
        rc |= expect_int_eq("non-finite cqpsk nco has no estimate", static_cast<int>(select_estimate(carrier).source),
                            static_cast<int>(RtlAutoPpmSource::None));

        RtlAutoPpmSignalMetrics phase = {};
        phase.tracking_enable = 1;
        phase.phase_cfo_hz = nonfinite_double(bits);
        rc |= expect_int_eq("non-finite tracked phase has no estimate", static_cast<int>(select_estimate(phase).source),
                            static_cast<int>(RtlAutoPpmSource::None));
    }
    return rc;
}

static int
test_nonfinite_estimate_never_applies(void) {
    int rc = 0;
    const uint32_t freq_hz = 851000000U;
    for (uint64_t bits : kNonFiniteBits) {
        RtlAutoPpmController controller;
        RtlAutoPpmConfig config = {};
        controller.reset(0, freq_hz);
        RtlAutoPpmInputs inputs = make_inputs(0, 0, freq_hz, 0.0, RtlAutoPpmSource::CarrierTotal);
        inputs.estimate.error_hz = nonfinite_double(bits);
        RtlAutoPpmUpdate update = controller.update(config, inputs);
        rc |= expect_int_eq("non-finite residual does not apply at once", update.apply_ppm, 0);
        inputs.now_ms = 4000;
        update = controller.update(config, inputs);
        rc |= expect_int_eq("non-finite residual does not apply after observation", update.apply_ppm, 0);
        rc |= expect_int_eq("non-finite residual keeps the ppm", update.new_ppm, 0);
    }
    return rc;
}

static int
test_select_estimate_accepts_large_finite_cqpsk_nco(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.cqpsk_enable = 1;
    metrics.tracking_enable = 1;
    metrics.carrier_lock = 1;
    metrics.nco_cfo_hz = -68000.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |= expect_int_eq("large cqpsk nco source", static_cast<int>(estimate.source),
                        static_cast<int>(RtlAutoPpmSource::CarrierTotal));
    rc |= expect_double_close("large cqpsk nco error", estimate.error_hz, -68000.0, 1e-9);
    return rc;
}

static int
test_select_estimate_prefers_cqpsk_nco_after_lock(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.cqpsk_enable = 1;
    metrics.tracking_enable = 1;
    metrics.carrier_lock = 1;
    metrics.nco_cfo_hz = 1200.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |= expect_int_eq("cqpsk carrier source", static_cast<int>(estimate.source),
                        static_cast<int>(RtlAutoPpmSource::CarrierTotal));
    rc |= expect_double_close("cqpsk carrier error", estimate.error_hz, 1200.0, 1e-9);
    return rc;
}

static int
test_select_estimate_rejects_cqpsk_without_lock(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.cqpsk_enable = 1;
    metrics.tracking_enable = 1;
    metrics.nco_cfo_hz = 950.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |= expect_int_eq("cqpsk no-lock source", static_cast<int>(estimate.source),
                        static_cast<int>(RtlAutoPpmSource::None));
    rc |= expect_double_close("cqpsk no-lock error", estimate.error_hz, 0.0, 1e-9);
    return rc;
}

static int
test_select_estimate_prefers_non_cqpsk_phase_tracking(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.tracking_enable = 1;
    metrics.nco_cfo_hz = -320.0;
    metrics.phase_cfo_hz = -320.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |= expect_int_eq("non-cqpsk phase source", static_cast<int>(estimate.source),
                        static_cast<int>(RtlAutoPpmSource::PhaseResidual));
    rc |= expect_double_close("non-cqpsk phase error", estimate.error_hz, -320.0, 1e-9);
    return rc;
}

static int
test_select_estimate_uses_tracked_phase(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.tracking_enable = 1;
    metrics.phase_cfo_hz = 180.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |= expect_int_eq("tracked phase-only source", static_cast<int>(estimate.source),
                        static_cast<int>(RtlAutoPpmSource::PhaseResidual));
    rc |= expect_double_close("tracked phase-only error", estimate.error_hz, 180.0, 1e-9);
    return rc;
}

static int
test_select_estimate_rejects_untracked_phase_only_non_cqpsk(void) {
    int rc = 0;
    RtlAutoPpmSignalMetrics metrics = {};
    metrics.phase_cfo_hz = -320.0;

    RtlAutoPpmEstimate estimate = select_estimate(metrics);
    rc |=
        expect_int_eq("phase-only source", static_cast<int>(estimate.source), static_cast<int>(RtlAutoPpmSource::None));
    rc |= expect_double_close("phase-only error", estimate.error_hz, 0.0, 1e-9);
    return rc;
}

static int
test_fsk_dc_estimate_uses_hardware_ppm_correction_sign(void) {
    int rc = 0;
    const int sample_rate_hz = 48000;
    const uint32_t tuned_freq_hz = 480000000U;
    const double dc_rad_per_sample = (2.0 * std::acos(-1.0) * 960.0) / static_cast<double>(sample_rate_hz);

    double cfo_hz = rtl_auto_ppm_fsk_dc_est_to_cfo_hz(dc_rad_per_sample, sample_rate_hz);
    rc |= expect_double_close("positive fsk dc requests negative correction", cfo_hz, -960.0, 1e-9);
    rc |= expect_double_close("negative fsk dc requests positive correction",
                              rtl_auto_ppm_fsk_dc_est_to_cfo_hz(-dc_rad_per_sample, sample_rate_hz), 960.0, 1e-9);

    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    controller.reset(0, tuned_freq_hz);

    RtlAutoPpmInputs inputs = make_inputs(0, 0, tuned_freq_hz, 0.0, RtlAutoPpmSource::PhaseResidual);
    inputs.estimate.error_hz = cfo_hz;
    RtlAutoPpmUpdate update = controller.update(config, inputs);
    rc |= expect_int_eq("positive fsk dc waits for observation", update.apply_ppm, 0);

    inputs.now_ms = 5001;
    update = controller.update(config, inputs);
    rc |= expect_int_eq("positive fsk dc decrements hardware ppm", update.apply_ppm, 1);
    rc |= expect_int_eq("positive fsk dc correction step", update.new_ppm, -2);
    return rc;
}

static int
test_carrier_estimate_applies_direct_correction_then_locks(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("initial carrier step not immediate", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("carrier step applies after observation", update.apply_ppm, 1);
    rc |= expect_int_eq("carrier step follows residual sign", update.new_ppm, -8);
    rc |= expect_int_eq("carrier step keeps training active", update.training, 1);
    rc |= expect_int_eq("carrier step stays unlocked", update.locked, 0);
    rc |= expect_true("carrier step enters settle cooldown", update.cooldown_ticks > 0);

    update = controller.update(config, make_inputs(5000, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("settle keeps training active", update.training, 1);
    rc |= expect_true("settle still exposes cooldown", update.cooldown_ticks > 0);

    update = controller.update(config, make_inputs(6500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("post-settle zero error keeps training", update.training, 1);
    rc |= expect_int_eq("post-settle zero error stays unlocked", update.locked, 0);

    update = controller.update(config, make_inputs(9500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("stable zero locks", update.locked, 1);
    rc |= expect_int_eq("stable zero exits training", update.training, 0);
    rc |= expect_int_eq("lock stores corrected ppm", update.lock_ppm, -8);
    return rc;
}

static int
test_external_ppm_change_resets_observation_window(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 460000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -6.0, RtlAutoPpmSource::PhaseResidual));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(3000, 2, freq_hz, -6.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("external ppm change clears immediate apply", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(8001, 2, freq_hz, -6.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("new observation can apply after reset", update.apply_ppm, 1);
    rc |= expect_int_eq("new observation builds on external ppm", update.new_ppm, -4);
    rc |= expect_int_eq("new observation remains in training", update.training, 1);
    rc |= expect_int_eq("new observation stays unlocked", update.locked, 0);
    return rc;
}

static int
test_async_ppm_waits_for_applied_snapshot_before_retraining(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("async wait queues correction", update.apply_ppm, 1);
    rc |= expect_int_eq("async wait targets current applied ppm", update.new_ppm, -8);

    update = controller.update(config, make_inputs(9000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("async wait does not reapply before hardware ack", update.apply_ppm, 0);
    rc |= expect_int_eq("async wait stays in training", update.training, 1);
    rc |= expect_int_eq("async wait stays unlocked", update.locked, 0);

    update = controller.update(config, make_inputs(9500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("async wait resumes from applied ppm", update.apply_ppm, 0);
    rc |= expect_int_eq("async wait starts fresh post-apply observation", update.training, 1);
    rc |= expect_int_eq("async wait remains unlocked until hold time", update.locked, 0);

    update = controller.update(config, make_inputs(12501, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("async wait can lock after applied ppm settles", update.locked, 1);
    rc |= expect_int_eq("async wait lock stores applied ppm", update.lock_ppm, -8);
    return rc;
}

static int
test_requested_ppm_change_blocks_retraining_until_applied(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("auto step queues before manual override", update.apply_ppm, 1);
    rc |= expect_int_eq("auto step baseline before manual override", update.new_ppm, -8);

    RtlAutoPpmInputs manual_pending = make_inputs(4100, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal);
    manual_pending.requested_ppm = 5;
    update = controller.update(config, manual_pending);
    rc |= expect_int_eq("manual pending suppresses auto reapply", update.apply_ppm, 0);
    rc |= expect_int_eq("manual pending keeps training active", update.training, 1);
    rc |= expect_int_eq("manual pending keeps controller unlocked", update.locked, 0);

    manual_pending.now_ms = 8000;
    update = controller.update(config, manual_pending);
    rc |= expect_int_eq("manual pending continues blocking retrain", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(9000, 5, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("manual apply ack restarts observation", update.apply_ppm, 0);
    rc |= expect_int_eq("manual apply ack stays in training", update.training, 1);

    update = controller.update(config, make_inputs(12999, 5, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("manual apply requires fresh observation window", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(13000, 5, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("manual apply can retrain after new window", update.apply_ppm, 1);
    rc |= expect_int_eq("manual apply builds on manual baseline", update.new_ppm, -3);
    return rc;
}

static int
test_canceled_requested_ppm_waits_for_controller_request_to_clear(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("cancel setup queues correction", update.apply_ppm, 1);
    rc |= expect_int_eq("cancel setup targets requested correction", update.new_ppm, -8);

    RtlAutoPpmInputs canceled = make_inputs(4500, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal);
    canceled.requested_ppm = 0;
    canceled.controller_queued_request = make_request_state(1, -8, 1);
    update = controller.update(config, canceled);
    rc |= expect_int_eq("cancel does not clear while request still live", update.apply_ppm, 0);
    rc |= expect_int_eq("cancel keeps controller training while live", update.training, 1);
    rc |= expect_true("cancel keeps cooldown while live request exists", update.cooldown_ticks > 0);

    canceled.now_ms = 7000;
    canceled.controller_queued_request = make_request_state(0, 0, 0);
    update = controller.update(config, canceled);
    rc |= expect_int_eq("cancel clears once request is gone", update.apply_ppm, 0);
    rc |= expect_int_eq("cancel restarts training after request clears", update.training, 1);
    rc |= expect_int_eq("cancel clears cooldown after request clears", update.cooldown_ticks, 0);

    update = controller.update(config, make_inputs(10999, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("cancel needs full fresh observation", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(11000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("cancel allows retraining after fresh window", update.apply_ppm, 1);
    rc |= expect_int_eq("cancel reuses current applied ppm baseline", update.new_ppm, -8);
    return rc;
}

static int
test_overlapped_active_and_queued_requests_keep_training_hold(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("overlap setup queues correction", update.apply_ppm, 1);
    rc |= expect_int_eq("overlap setup targets requested correction", update.new_ppm, -8);

    RtlAutoPpmInputs overlapped = make_inputs(4500, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal);
    overlapped.requested_ppm = 0;
    overlapped.controller_active_request = make_request_state(1, 5, 10);
    overlapped.controller_queued_request = make_request_state(1, -8, 11);
    update = controller.update(config, overlapped);
    rc |= expect_int_eq("overlap keeps queued correction from disappearing", update.apply_ppm, 0);
    rc |= expect_int_eq("overlap keeps training active while queued request exists", update.training, 1);
    rc |= expect_int_eq("overlap keeps controller unlocked", update.locked, 0);
    rc |= expect_true("overlap keeps cooldown while queued request exists", update.cooldown_ticks > 0);

    update = controller.update(config, make_inputs(7000, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("overlap apply ack restarts observation", update.apply_ppm, 0);
    rc |= expect_int_eq("overlap apply ack stays in training", update.training, 1);
    rc |= expect_int_eq("overlap apply ack remains unlocked", update.locked, 0);
    return rc;
}

static int
test_positive_residual_increases_applied_ppm(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 771000000U;

    controller.reset(12, freq_hz);
    (void)controller.update(config, make_inputs(0, 12, freq_hz, 5.0, RtlAutoPpmSource::PhaseResidual));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(5000, 12, freq_hz, 5.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("positive residual applies", update.apply_ppm, 1);
    rc |= expect_int_eq("positive residual adds to ppm", update.new_ppm, 17);
    rc |= expect_int_eq("positive residual remains in training", update.training, 1);
    rc |= expect_int_eq("positive residual stays unlocked", update.locked, 0);
    return rc;
}

static int
test_deadband_reentry_restarts_observation_window(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 771000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -0.55, RtlAutoPpmSource::PhaseResidual));
    (void)controller.update(config, make_inputs(3000, 0, freq_hz, -0.10, RtlAutoPpmSource::PhaseResidual));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(7000, 0, freq_hz, -1.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("deadband reentry does not apply immediately", update.apply_ppm, 0);

    update = controller.update(config, make_inputs(12001, 0, freq_hz, -1.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("deadband reentry applies after fresh observation", update.apply_ppm, 1);
    rc |= expect_int_eq("deadband reentry correction direction", update.new_ppm, -1);
    return rc;
}

static int
test_locked_session_ignores_same_channel_drift(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(6500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate locked =
        controller.update(config, make_inputs(9500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("same-channel drift setup reaches lock", locked.locked, 1);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(10000, -8, freq_hz, -2.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("same-channel drift keeps active lock", update.locked, 1);
    rc |= expect_int_eq("same-channel drift stays out of training", update.training, 0);
    rc |= expect_int_eq("same-channel drift never applies after lock", update.apply_ppm, 0);
    rc |= expect_int_eq("same-channel drift preserves lock ppm", update.lock_ppm, locked.lock_ppm);
    rc |=
        expect_double_close("same-channel drift preserves last lock snr", update.lock_snr_db, locked.lock_snr_db, 1e-9);
    rc |= expect_double_close("same-channel drift preserves last lock df", update.lock_df_hz, locked.lock_df_hz, 1e-9);

    update = controller.update(config, make_inputs(14001, -8, freq_hz, -2.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("same-channel drift still does not apply later", update.apply_ppm, 0);
    rc |= expect_int_eq("same-channel drift keeps current ppm", update.new_ppm, -8);
    rc |= expect_int_eq("same-channel drift still stays out of training", update.training, 0);
    rc |= expect_int_eq("same-channel drift still stays locked", update.locked, 1);
    return rc;
}

static int
test_locked_session_keeps_sub_deadband_same_channel_drift_locked(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(6500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate locked =
        controller.update(config, make_inputs(9500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("moderate drift setup reaches lock", locked.locked, 1);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(10000, -8, freq_hz, 0.3, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("moderate drift first sample keeps lock", update.locked, 1);
    rc |= expect_int_eq("moderate drift first sample keeps training idle", update.training, 0);
    rc |= expect_double_close("moderate drift first sample exports filtered ppm", update.est_ppm, 0.3, 1e-9);
    rc |= expect_double_close("moderate drift first sample exports filtered df", update.df_hz, 255.3, 1e-6);

    update = controller.update(config, make_inputs(10500, -8, freq_hz, 0.3, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("sub-deadband drift above zero-lock hz keeps lock", update.locked, 1);
    rc |= expect_int_eq("sub-deadband drift above zero-lock hz stays out of training", update.training, 0);
    rc |= expect_int_eq("sub-deadband drift above zero-lock hz does not apply", update.apply_ppm, 0);
    rc |= expect_int_eq("sub-deadband drift above zero-lock hz preserves lock ppm", update.lock_ppm, locked.lock_ppm);
    rc |= expect_double_close("sub-deadband drift above zero-lock hz exports filtered ppm", update.est_ppm, 0.3, 1e-9);
    rc |= expect_double_close("sub-deadband drift above zero-lock hz exports filtered df", update.df_hz, 255.3, 1e-6);
    return rc;
}

static int
test_sub_deadband_residual_locks_without_dither_with_default_config(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 769768750U;
    const double residual_hz = 100.5;
    const double residual_ppm = (residual_hz * 1.0e6) / static_cast<double>(freq_hz);

    controller.reset(0, freq_hz);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(1000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("sub-deadband residual does not apply immediately", update.apply_ppm, 0);
    rc |= expect_int_eq("sub-deadband residual starts in training", update.training, 1);
    rc |= expect_int_eq("sub-deadband residual starts unlocked", update.locked, 0);

    update = controller.update(config, make_inputs(4000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("sub-deadband residual can lock", update.locked, 1);
    rc |= expect_int_eq("sub-deadband residual exits training", update.training, 0);
    rc |= expect_int_eq("sub-deadband residual keeps ppm at zero", update.lock_ppm, 0);

    update = controller.update(config, make_inputs(7000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("locked sub-deadband residual does not dither", update.apply_ppm, 0);
    rc |= expect_int_eq("locked sub-deadband residual stays locked", update.locked, 1);
    rc |= expect_int_eq("locked sub-deadband residual stays out of training", update.training, 0);
    return rc;
}

static int
test_sub_deadband_residual_locks_with_zero_lock_hz_below_deadband_floor(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 769768750U;
    const double residual_hz = 100.5;
    const double residual_ppm = (residual_hz * 1.0e6) / static_cast<double>(freq_hz);

    config.zero_lock_hz = residual_hz - 5.0;

    controller.reset(0, freq_hz);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(1000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock hz starts in training", update.training, 1);
    rc |= expect_int_eq("tight zero-lock hz starts unlocked", update.locked, 0);

    update = controller.update(config, make_inputs(4000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock hz still locks below deadband floor", update.locked, 1);
    rc |= expect_int_eq("tight zero-lock hz exits training after lock hold", update.training, 0);
    rc |= expect_int_eq("tight zero-lock hz keeps ppm at zero", update.lock_ppm, 0);

    update = controller.update(config, make_inputs(7000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock hz still avoids dithering", update.apply_ppm, 0);
    rc |= expect_int_eq("tight zero-lock hz remains locked", update.locked, 1);
    return rc;
}

static int
test_sub_deadband_residual_locks_with_zero_lock_ppm_below_deadband_floor(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 769768750U;
    const double residual_hz = 100.5;
    const double residual_ppm = (residual_hz * 1.0e6) / static_cast<double>(freq_hz);

    config.zero_lock_ppm = residual_ppm - 0.01;

    controller.reset(0, freq_hz);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(1000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock ppm starts in training", update.training, 1);
    rc |= expect_int_eq("tight zero-lock ppm starts unlocked", update.locked, 0);

    update = controller.update(config, make_inputs(4000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock ppm still locks below deadband floor", update.locked, 1);
    rc |= expect_int_eq("tight zero-lock ppm exits training after lock hold", update.training, 0);
    rc |= expect_int_eq("tight zero-lock ppm keeps ppm at zero", update.lock_ppm, 0);

    update = controller.update(config, make_inputs(7000, 0, freq_hz, residual_ppm, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("tight zero-lock ppm still avoids dithering", update.apply_ppm, 0);
    rc |= expect_int_eq("tight zero-lock ppm remains locked", update.locked, 1);
    return rc;
}

static int
test_frequency_change_during_training_restarts_observation(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_a_hz = 851000000U;
    const uint32_t freq_b_hz = 935000000U;

    controller.reset(0, freq_a_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_a_hz, -8.0, RtlAutoPpmSource::PhaseResidual));

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(3000, 0, freq_b_hz, -8.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("retune during training does not apply immediately", update.apply_ppm, 0);
    rc |= expect_int_eq("retune during training keeps cooldown clear", update.cooldown_ticks, 0);

    update = controller.update(config, make_inputs(11001, 0, freq_b_hz, -8.0, RtlAutoPpmSource::PhaseResidual));
    rc |= expect_int_eq("retune observation can apply on new channel", update.apply_ppm, 1);
    rc |= expect_int_eq("retune observation applies from current ppm", update.new_ppm, -8);
    rc |= expect_int_eq("retune observation stays unlocked", update.locked, 0);
    rc |= expect_int_eq("retune observation keeps training active", update.training, 1);
    return rc;
}

static int
test_frequency_change_keeps_session_lock_after_lock_carry(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_a_hz = 851000000U;
    const uint32_t freq_b_hz = 935000000U;

    controller.reset(0, freq_a_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_a_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(4000, 0, freq_a_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(6500, -8, freq_a_hz, 0.02, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate locked =
        controller.update(config, make_inputs(9500, -8, freq_a_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("lock setup reaches zero lock", locked.locked, 1);
    rc |= expect_int_eq("lock setup stores corrected ppm", locked.lock_ppm, -8);

    RtlAutoPpmInputs invalid_inputs = {};
    invalid_inputs.now_ms = 9560;
    invalid_inputs.enabled = 1;
    invalid_inputs.current_ppm = -8;
    invalid_inputs.requested_ppm = -8;
    invalid_inputs.tuned_freq_hz = freq_b_hz;
    invalid_inputs.signal_power_db = -40.0;
    invalid_inputs.gate_snr_db = 12.0;
    invalid_inputs.spec_snr_db = 10.0;

    RtlAutoPpmUpdate update = controller.update(config, invalid_inputs);
    rc |= expect_int_eq("retune preserves locked flag", update.locked, 1);
    rc |= expect_int_eq("retune stays out of training", update.training, 0);
    rc |= expect_int_eq("retune preserves stored lock ppm", update.lock_ppm, -8);
    rc |= expect_double_close("retune preserves stored lock snr", update.lock_snr_db, locked.lock_snr_db, 1e-9);
    rc |= expect_double_close("retune preserves stored lock df", update.lock_df_hz, locked.lock_df_hz, 1e-9);

    update = controller.update(config, make_inputs(9700, -8, freq_b_hz, 3.5, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("new-channel drift keeps carried lock", update.locked, 1);
    rc |= expect_int_eq("new-channel drift stays out of training", update.training, 0);
    rc |= expect_int_eq("new-channel drift never applies after lock", update.apply_ppm, 0);
    rc |= expect_int_eq("new-channel drift preserves last lock ppm", update.lock_ppm, locked.lock_ppm);
    rc |=
        expect_double_close("new-channel drift preserves last lock snr", update.lock_snr_db, locked.lock_snr_db, 1e-9);
    rc |= expect_double_close("new-channel drift preserves last lock df", update.lock_df_hz, locked.lock_df_hz, 1e-9);

    update = controller.update(config, make_inputs(13701, -8, freq_b_hz, 3.5, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("new-channel drift still does not retrain later", update.apply_ppm, 0);
    rc |= expect_int_eq("new-channel drift keeps current ppm", update.new_ppm, -8);
    rc |= expect_int_eq("new-channel drift stays locked later", update.locked, 1);
    rc |= expect_int_eq("new-channel drift stays out of training later", update.training, 0);
    return rc;
}

static int
test_locked_session_ignores_external_ppm_change(void) {
    int rc = 0;
    RtlAutoPpmController controller;
    RtlAutoPpmConfig config = {};
    const uint32_t freq_hz = 851000000U;

    controller.reset(0, freq_hz);
    (void)controller.update(config, make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(4000, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    (void)controller.update(config, make_inputs(6500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));

    RtlAutoPpmUpdate locked =
        controller.update(config, make_inputs(9500, -8, freq_hz, 0.02, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("manual-reset setup reaches lock", locked.locked, 1);

    RtlAutoPpmUpdate update =
        controller.update(config, make_inputs(10000, -4, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("external ppm change keeps active lock", update.locked, 1);
    rc |= expect_int_eq("external ppm change does not apply", update.apply_ppm, 0);
    rc |= expect_int_eq("external ppm change preserves lock snapshot", update.lock_ppm, locked.lock_ppm);
    rc |= expect_int_eq("external ppm change stays out of training", update.training, 0);

    update = controller.update(config, make_inputs(14001, -4, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal));
    rc |= expect_int_eq("external ppm change still does not rearm later", update.apply_ppm, 0);
    rc |= expect_int_eq("external ppm change keeps current ppm", update.new_ppm, -4);
    rc |= expect_int_eq("external ppm change stays locked later", update.locked, 1);
    rc |= expect_int_eq("external ppm change stays out of training later", update.training, 0);
    return rc;
}

/* Disabled updates must produce exactly the same status with only the applied setting supplied. Exercise disable
 * from training and a carried lock, repeated disabled updates, and re-enable so skipping unused live measurements
 * cannot change the next training session either. */
static int
test_disabled_update_needs_only_applied_setting(void) {
    int rc = 0;
    RtlAutoPpmController full_controller;
    RtlAutoPpmController lean_controller;
    RtlAutoPpmConfig config = {};
    config.min_power_db = -65.0;
    const int enabled[] = {0, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1};
    for (size_t i = 0; i < sizeof(enabled) / sizeof(enabled[0]); ++i) {
        auto full = make_inputs(i * 5000U, -8, 851000000U, 0.02, RtlAutoPpmSource::CarrierTotal);
        full.enabled = enabled[i];
        auto lean = full;
        RtlAutoPpmConfig lean_config = config;
        if (!full.enabled) {
            lean = {};
            lean.current_ppm = full.current_ppm;
            lean.tuned_freq_hz = full.tuned_freq_hz;
            lean_config = {};
            full.requested_ppm = 15;
            full.controller_queued_request = make_request_state(1, 15, 77U);
            full.controller_active_request = make_request_state(1, 9, 76U);
        }
        const auto a = full_controller.update(config, full);
        const auto b = lean_controller.update(lean_config, lean);
        rc |= expect_true("minimal disabled inputs preserve control status",
                          a.apply_ppm == b.apply_ppm && a.new_ppm == b.new_ppm && a.locked == b.locked
                              && a.training == b.training && a.last_dir == b.last_dir
                              && a.cooldown_ticks == b.cooldown_ticks && a.lock_ppm == b.lock_ppm);
        rc |= expect_double_close("minimal disabled inputs preserve SNR", a.snr_db, b.snr_db, 0.0);
        rc |= expect_double_close("minimal disabled inputs preserve CFO", a.df_hz, b.df_hz, 0.0);
        rc |= expect_double_close("minimal disabled inputs preserve estimate", a.est_ppm, b.est_ppm, 0.0);
        rc |= expect_double_close("minimal disabled inputs preserve lock SNR", a.lock_snr_db, b.lock_snr_db, 0.0);
        rc |= expect_double_close("minimal disabled inputs preserve lock CFO", a.lock_df_hz, b.lock_df_hz, 0.0);
    }
    return rc;
}

/* Issue #1037 D4 (B19): the controller's minimum SNR comes from the published runtime config alone, which takes 0..60
   dB. Before, 50 reached the controller only through a float copy in the options (the variable's 0..40 refused it),
   so whatever set the variable (the terminal, a host) and the controller could disagree. A carrier step at a gate SNR
   below the published minimum is held; above it, it applies. */
static int
test_controller_snr_comes_from_the_runtime_config(void) {
    int rc = 0;
    /* The other auto-PPM settings at known values: an exported power floor above the inputs' -40 dB would hold the
       step this test expects to apply, whatever the SNR. */
    static const char* const exported[] = {"DSD_NEO_AUTO_PPM_SNR_DB", "DSD_NEO_AUTO_PPM_PWR_DB",
                                           "DSD_NEO_AUTO_PPM_ZEROLOCK_PPM", "DSD_NEO_AUTO_PPM_ZEROLOCK_HZ",
                                           "DSD_NEO_AUTO_PPM_FREEZE"};
    for (const char* name : exported) {
        (void)dsd_test_unsetenv(name);
    }

    static const struct {
        const char* text;
        double want;
    } cases[] = {{"50", 50.0}, {"60", 60.0}, {"0", 0.0}, {"61", 6.0}, {"nan", 6.0}};

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        rc |= expect_true("set the SNR",
                          dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", cases[i].text) == 0);
        dsd_neo_config_init();
        double snr = -1.0;
        double pwr = 0.0;
        double zppm = 0.0;
        double zhz = 0.0;
        rtl_stream_test_auto_ppm_config(&snr, &pwr, &zppm, &zhz);
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "published SNR %s", cases[i].text);
        rc |= expect_double_close(label, snr, cases[i].want, 1e-12);
    }

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    rc |= expect_true("set SNR 50", dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "50") == 0);
    rc |= expect_true("a permissive power floor",
                      dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_PWR_DB", "-120") == 0);
    dsd_neo_config_init();
    RtlAutoPpmConfig config = {};
    rtl_stream_test_auto_ppm_config(&config.min_snr_db, &config.min_power_db, &config.zero_lock_ppm,
                                    &config.zero_lock_hz);
    const uint32_t freq_hz = 851000000U;
    for (int above = 0; above < 2; above++) {
        RtlAutoPpmController controller;
        controller.reset(0, freq_hz);
        RtlAutoPpmInputs in = make_inputs(0, 0, freq_hz, -8.0, RtlAutoPpmSource::CarrierTotal);
        in.gate_snr_db = above ? 55.0 : 45.0;
        in.spec_snr_db = in.gate_snr_db;
        (void)controller.update(config, in);
        in.now_ms = 4000;
        const RtlAutoPpmUpdate update = controller.update(config, in);
        rc |= expect_int_eq(above ? "a step above the published SNR applies" : "a step below the published SNR waits",
                            update.apply_ppm, above);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* The helper the assertions rest on: a NaN is never close. */
static int
test_expect_double_close_refuses_nan(void) {
    const double nan_value = std::nan("");
    DSD_FPRINTF(stderr, "(two expected FAIL lines follow)\n");
    if (expect_double_close("nan got (expected to fail)", nan_value, 1.0, 1e9) == 0
        || expect_double_close("nan want (expected to fail)", 1.0, nan_value, 1e9) == 0) {
        DSD_FPRINTF(stderr, "FAIL: expect_double_close passed a NaN\n");
        return 1;
    }
    return expect_double_close("finite", 1.0, 1.0, 0.0);
}

int
main(void) {
    int rc = 0;
    rc |= test_expect_double_close_refuses_nan();
    rc |= test_controller_snr_comes_from_the_runtime_config();
    rc |= test_disabled_update_needs_only_applied_setting();
    rc |= test_select_estimate_accepts_large_finite_cqpsk_nco();
    rc |= test_select_estimate_rejects_nonfinite_cfo();
    rc |= test_nonfinite_estimate_never_applies();
    rc |= test_select_estimate_prefers_cqpsk_nco_after_lock();
    rc |= test_select_estimate_rejects_cqpsk_without_lock();
    rc |= test_select_estimate_prefers_non_cqpsk_phase_tracking();
    rc |= test_select_estimate_uses_tracked_phase();
    rc |= test_select_estimate_rejects_untracked_phase_only_non_cqpsk();
    rc |= test_fsk_dc_estimate_uses_hardware_ppm_correction_sign();
    rc |= test_carrier_estimate_applies_direct_correction_then_locks();
    rc |= test_external_ppm_change_resets_observation_window();
    rc |= test_async_ppm_waits_for_applied_snapshot_before_retraining();
    rc |= test_requested_ppm_change_blocks_retraining_until_applied();
    rc |= test_canceled_requested_ppm_waits_for_controller_request_to_clear();
    rc |= test_overlapped_active_and_queued_requests_keep_training_hold();
    rc |= test_positive_residual_increases_applied_ppm();
    rc |= test_deadband_reentry_restarts_observation_window();
    rc |= test_locked_session_ignores_same_channel_drift();
    rc |= test_locked_session_keeps_sub_deadband_same_channel_drift_locked();
    rc |= test_sub_deadband_residual_locks_without_dither_with_default_config();
    rc |= test_sub_deadband_residual_locks_with_zero_lock_hz_below_deadband_floor();
    rc |= test_sub_deadband_residual_locks_with_zero_lock_ppm_below_deadband_floor();
    rc |= test_frequency_change_during_training_restarts_observation();
    rc |= test_frequency_change_keeps_session_lock_after_lock_carry();
    rc |= test_locked_session_ignores_external_ppm_change();
    return rc ? 1 : 0;
}
