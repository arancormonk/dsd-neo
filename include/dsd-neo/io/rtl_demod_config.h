// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RTL-SDR demodulation configuration helpers.
 *
 * Provides a small surface for configuring the demodulation state and
 * related runtime DSP settings used by the RTL-SDR stream pipeline.
 * Exposes only pointer types so callers avoid heavy struct includes.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEMOD_CONFIG_H_
#define DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEMOD_CONFIG_H_

#include <dsd-neo/core/opts_fwd.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct demod_state;
struct output_state;

/* Runtime-config toggles shared with RTL stream/device modules. */
extern int disable_fs4_shift;

/**
 * Initialize the demodulator state for the requested mode (digital,
 * analog, or RO2) and attach its output ring target.
 *
 * @param demod            Demodulator state to initialize.
 * @param output           Output ring state used as the demod target.
 * @param opts             Decoder options (mode flags).
 * @param rtl_dsp_bw_hz    DSP baseband bandwidth in Hz.
 */
void rtl_demod_init_for_mode(struct demod_state* demod, struct output_state* output, const dsd_opts* opts,
                             int rtl_dsp_bw_hz);

/**
 * Apply environment- and options-driven DSP configuration to the
 * demodulator (resampler target and CQPSK path/timing settings).
 *
 * @param demod Demodulator state.
 * @param opts  Decoder options (CLI/runtime flags).
 */
void rtl_demod_config_from_env_and_opts(struct demod_state* demod, const dsd_opts* opts);

/**
 * Apply sensible defaults for digital vs analog modes when env/CLI
 * overrides are not present (CQPSK timing defaults, TED SPS, etc.).
 *
 * @param demod  Demodulator state.
 * @param opts   Decoder options (mode flags).
 * @param output Output state used to infer effective sample rate.
 */
void rtl_demod_select_defaults_for_mode(struct demod_state* demod, const dsd_opts* opts,
                                        const struct output_state* output);

/**
 * Put a digital stream that is being opened on a P25 Phase 2 voice channel's profile (rtl_stream_start_gate::p25p2, issue
 * #1072) in place of the options' default: 6000 sym/s, four levels, the CQPSK chain, over DSD_NEO_CQPSK too, and its
 * channel filter. After rtl_demod_config_from_env_and_opts(), before the rate chain is final:
 * rtl_demod_maybe_refresh_ted_sps_after_rate_change() then times it with its active profile preserved.
 *
 * @return 1, or 0 when the options open an audio monitor, which has no symbol clock.
 */
int rtl_demod_open_on_p25p2(struct demod_state* demod);

/**
 * Report the rate the digital FSK discriminator stream should be resampled to.
 *
 * Returns 0 when the stream must pass through untouched: for CQPSK symbol output, when the mode is off or the target
 * gives the symbol rate no whole number of samples, and in auto mode at 48 kHz and above unless a device forced a rate
 * that gives none. Below 48 kHz auto resamples every rate to the default 48 kHz target; toward a target of the user's
 * own (DSD_NEO_RESAMP) it keeps to the forced rule.
 *
 * @param demod Demodulator state.
 * @return Target rate in Hz, or 0 to bypass the resampler.
 */
int rtl_demod_digital_resample_target_hz(const struct demod_state* demod);

/**
 * Pure form of rtl_demod_digital_resample_target_hz(): the digital stream's resample target for the given policy
 * inputs, or 0 when the stream is not resampled.
 */
int rtl_demod_digital_resample_target_for(int output_kind, int digital_resample_mode, int resamp_target_hz,
                                          int symbol_rate_hz, int complex_rate_hz, int capture_rate_device_forced);

/**
 * The rate full_demod() emits ahead of the output resampler: demod_state::complex_rate on the CQPSK and FSK
 * discriminator paths, which never post-decimate, and demod_state::rate_out on the audio monitor.
 */
int rtl_demod_emitted_rate_hz(const struct demod_state* demod);

/**
 * Output rate of the analog monitor stream for a demod rate: the resampler target when the monitor resamples to it,
 * otherwise @p rate_out_hz.
 */
int rtl_demod_monitor_output_rate_for(int resamp_target_hz, int rate_out_hz);

/**
 * The output resampler's ratio from @p in_rate_hz to @p target_hz, reduced to @p L / @p M (either may be NULL).
 *
 * @return 1 when the resampler may run it, 0 when it stays off: an expansion over 12, or a ratio the resampler cannot
 *         design (dsd_resampler_ratio_designable()). Stream open, retunes and rtl_demod_monitor_output_rate_for() all
 *         decide by it, so the rate they publish is the rate the samples have.
 */
int rtl_demod_resampler_ratio(int in_rate_hz, int target_hz, int* L, int* M);

/**
 * The channel width @p kind is requested at: @p explicit_width_hz when positive, otherwise 0 (the legacy default) for
 * NFM and the kind's default for AM. Only the unset NFM default keeps the historical enable rule and WIDE fallback;
 * every requested width turns the channel filter on and is validated.
 */
int rtl_demod_analog_requested_width_hz(int kind, int explicit_width_hz);

/**
 * Check the analog channel a stream would run at @p rate_hz.
 *
 * Refuses a negative @p explicit_width_hz (only 0 selects the default), a requested width while DSD_NEO_CHANNEL_LPF=0
 * turns the channel filter off, and a requested width the rate cannot realize (dsd_analog_width_check()). The unset
 * NFM default (@p explicit_width_hz 0 with FM) never fails: it keeps the historical filter behaviour. The unset AM
 * default is checked like an explicit width (see rtl_demod_analog_requested_width_hz()). @p rate_hz <= 0 means no DSP
 * rate is known yet (no stream running): then only the kind, environment and range rules apply, and the next stream
 * open checks the width against the rate it delivers.
 *
 * @return 0 when the stream may run it, -1 with an actionable message in @p err otherwise.
 */
int rtl_demod_check_analog_channel(int kind, int explicit_width_hz, int rate_hz, char* err, size_t err_size);

/**
 * Put @p demod on the analog channel for @p kind at its current rates.
 *
 * Marks the analog family, selects the WIDE profile, and sets the channel width: a requested width (explicit, or the
 * AM default; rtl_demod_analog_requested_width_hz()) turns the channel LPF on; the unset NFM default keeps the enable
 * decision stream configuration made (DSD_NEO_CHANNEL_LPF, else rate_in >= 20 kHz; channel_lpf_default_enable) and
 * falls back to the legacy WIDE design (width 0) where the rate cannot fit the default width. Does not validate; see
 * rtl_demod_check_analog_channel().
 *
 * @return 1 when the channel filter configuration changed, else 0.
 */
int rtl_demod_apply_analog_channel(struct demod_state* demod, int kind, int explicit_width_hz);

/**
 * Resolve the analog channel again after rate_out changed under a running stream (a retune the device settled on
 * another rate). The unset default moves between the default width and the legacy WIDE design as the new rate
 * allows. An explicit width stays as requested, never clamped or swapped for another design; when the new rate cannot
 * realize it the channel has no width-driven plan, so the caller must not run the stream on it (the RTL stream refuses
 * a retune that lands there, and stops when the device will not leave such a rate). No-op unless the analog monitor
 * output is running on the analog channel (dsd_demod_analog_monitor_active()): CQPSK toggled on under the analog
 * family, or a typed digital scan row's symbol profile, keeps its own profile filter.
 *
 * @return 0, or -1 with the validator's text in @p err when the explicit width no longer fits the rate.
 */
int rtl_demod_refresh_analog_channel_for_rate(struct demod_state* demod, char* err, size_t err_size);

/**
 * Validate and apply the analog channel @p opts ask for once the rate chain is final (stream start): the checks of
 * rtl_demod_check_analog_channel() at complex_rate, the rate the channel filter runs at (an I/Q replay that decimates
 * after the demodulator runs it ahead of that decimator). No-op outside the analog family (including the M17
 * encoder). Where a SoapySDR or Airspy device or an I/Q replay sets the rate rather
 * than the RTL DSP bandwidth, a width it cannot filter is refused with the DSP bandwidths that fit it
 * (dsd_analog_width_check_at(), dsd_analog_width_rate_fix()): a device's capture rate is stepped to the DSP bandwidth,
 * and a replay re-plans its rate chain to it.
 *
 * @return 0 on success, -1 with the refusal text in @p err (the stream must not start).
 */
int rtl_demod_finalize_analog_channel(struct demod_state* demod, const dsd_opts* opts, char* err, size_t err_size);

/**
 * Load de-emphasis (when @p demod->deemph_wanted is set) and the audio LPF from the runtime config, then compute their
 * coefficients for the current rate_out. DSD_NEO_DEEMPH=off clears deemph and leaves deemph_wanted.
 *
 * @return 1 when the audio LPF is enabled.
 */
int rtl_demod_apply_audio_filters_from_config(struct demod_state* demod);

/**
 * Take the runtime config's audio filters on a running stream, before a block (issue #1183); nothing changed changes
 * nothing. A filter that stays on keeps its state, one switched on starts from the level the audio stands at. A changed
 * de-emphasis keeps the gain dsd_demod_deemph_compensation() gives and scales the audio instead
 * (demod_state::deemph_scale), but on the M17 encoder's monitor, which is read without that gain. A digital scan row on the analog family's monitor output runs the filters last loaded
 * (rtl_demod_apply_audio_filters_from_config()), and CQPSK leaves them as they are.
 */
void rtl_demod_follow_audio_config(struct demod_state* demod);

/** Recompute the de-emphasis and audio-LPF coefficients for @p demod->rate_out. */
void rtl_demod_refresh_audio_coefficients(struct demod_state* demod);

/**
 * Return the monitor audio state (de-emphasis, DC, audio LPF, squelch envelope, FM discriminator history and the AM
 * carrier estimate) to fresh-open values.
 */
void rtl_demod_reset_audio_monitor_state(struct demod_state* demod);

/** Clear the half-band and channel-LPF histories and their pending counts (each half-band stage's look-ahead and
 * phase, the channel FIR's held outputs): the single filter reset, dsd_demod_reset_filter_state(). */
void rtl_demod_clear_filter_histories(struct demod_state* demod);

/** Reset the rational resampler's phase and history. */
void rtl_demod_reset_resampler_state(struct demod_state* demod);

/**
 * Switch the analog demodulator kind and reset the monitor audio state.
 *
 * FM runs the discriminator with the configured de-emphasis; AM runs the envelope detector (dsd_am_demod()) with no
 * de-emphasis and without the I/Q DC blocker or I/Q balance (dsd_demod_iq_dc_block_active(),
 * dsd_demod_iq_balance_active()). Both estimates start over, since AM leaves them where FM last had them.
 *
 * @return 1 when the kind changed, 0 when already on it, -1 for an invalid kind.
 */
int rtl_demod_set_analog_kind(struct demod_state* demod, int kind);

/**
 * Note that a configured I/Q DC blocker is bypassed because the AM detector runs (dsd_demod_iq_dc_block_active()).
 * The first time both hold, per process, this logs a note saying so; the setting itself is kept for FM.
 *
 * @param iq_dc_block_enabled Non-zero when the I/Q DC blocker is configured on.
 * @param am_active           Non-zero when the AM detector runs (dsd_demod_am_active(), or the published AM kind).
 * @return 1 when the blocker is configured and bypassed for AM, else 0.
 */
int rtl_demod_note_am_iq_dc_bypass(int iq_dc_block_enabled, int am_active);

/**
 * Note that configured I/Q balance is bypassed because the AM detector runs (dsd_demod_iq_balance_active()), as
 * rtl_demod_note_am_iq_dc_bypass() notes the I/Q DC blocker: once per process, the setting itself kept for FM.
 *
 * @param iq_balance_enabled Non-zero when I/Q balance is configured on.
 * @param am_active          Non-zero when the AM detector runs (dsd_demod_am_active(), or the published AM kind).
 * @return 1 when I/Q balance is configured and bypassed for AM, else 0.
 */
int rtl_demod_note_am_iq_balance_bypass(int iq_balance_enabled, int am_active);

/**
 * Move a running front end to the analog family with the defaults a fresh analog open would choose (monitor output,
 * demodulator, de-emphasis and audio LPF from the config, analog channel, monitor resampler) and fresh filter state.
 * The capture rate chain is left alone. The caller clears the output ring.
 */
void rtl_demod_enter_analog_family(struct demod_state* demod, struct output_state* output, int kind,
                                   int explicit_width_hz, int rtl_dsp_bw_hz);

/**
 * The CQPSK family a digital open lands on when @p requested_cqpsk (1 CQPSK, 0 FSK discriminator, -1 none requested)
 * is what the mode asks for: DSD_NEO_CQPSK decides it when set, as it does at stream open, and otherwise
 * @p requested_cqpsk stands unchanged. A switch from the analog family to a digital mode resolves its CQPSK flag here,
 * so it lands where an open of that mode would.
 */
int rtl_demod_open_cqpsk_request(int requested_cqpsk);

/**
 * The CQPSK family a switch from the analog family to a digital mode lands on for @p requested_cqpsk (1 CQPSK, 0 FSK
 * discriminator, -1 none requested). With @p requested_is_explicit set and a request made (>= 0), the request is a
 * trunk-scan target's own choice and stands whatever DSD_NEO_CQPSK says, as it does on a retune that stays on the
 * digital family (issue #583); otherwise the switch lands where an open of the mode would
 * (rtl_demod_open_cqpsk_request()).
 */
int rtl_demod_landing_cqpsk(int requested_cqpsk, int requested_is_explicit);

/**
 * The channel profile a digital open filters with once it lands on @p landing_cqpsk, for a symbol profile whose
 * requester chose @p channel_profile for @p requested_cqpsk. With the channel filter off (@p channel_lpf_enabled 0:
 * DSD_NEO_CHANNEL_LPF=0, or the default rule below a 20 kHz DSP rate), an open on the FSK discriminator keeps the
 * WIDE profile whatever the mode. Where DSD_NEO_CQPSK moved the family off the request
 * (rtl_demod_open_cqpsk_request()), the requester's filter was chosen for the other family: an open filters CQPSK with
 * rtl_demod_cqpsk_channel_profile() (the TETRA profile at 18000 sym/s, the P25 CQPSK one otherwise), and a 4800 sym/s
 * P25 CQPSK request turned onto the FSK discriminator with the P25 C4FM one. A TETRA profile on the FSK discriminator,
 * requested there or turned onto it, filters with WIDE, as the stream then runs and publishes it. Otherwise
 * @p channel_profile stands unchanged.
 */
int rtl_demod_open_channel_profile(int landing_cqpsk, int requested_cqpsk, int channel_profile, int symbol_rate_hz,
                                   int channel_lpf_enabled);

/**
 * The channel profile CQPSK installs for @p symbol_rate_hz when it takes over the filter (an open on CQPSK, the CQPSK
 * toggle, a TED change): DSD_CH_LPF_PROFILE_TETRA at TETRA's 18000 sym/s, whose receive chain the TETRA profile
 * describes, and DSD_CH_LPF_PROFILE_P25_CQPSK at every other rate.
 */
int rtl_demod_cqpsk_channel_profile(int symbol_rate_hz);

/**
 * Move a running front end to the digital family with fresh-open digital defaults (FSK discriminator output, no
 * de-emphasis, profile channel filter, digital resampler policy) and fresh filter state. The symbol profile and
 * CQPSK family follow in a demod-profile request; @p cqpsk_enable (> 0 for CQPSK, after
 * rtl_demod_open_cqpsk_request()) and @p symbol_rate_hz (> 0, else the current one) name that profile, so the
 * resampler and the output rate in @p output are decided for it the way a fresh open of it would decide them. The
 * caller clears the output ring.
 */
void rtl_demod_enter_digital_family(struct demod_state* demod, struct output_state* output, int channel_profile,
                                    int cqpsk_enable, int symbol_rate_hz, int rtl_dsp_bw_hz);

/**
 * Recompute resampler configuration when the demod output rate changes,
 * updating output.rate accordingly.
 *
 * @param demod         Demodulator state.
 * @param output        Output state to update.
 * @param rtl_dsp_bw_hz DSP baseband bandwidth in Hz (fallback when rate_out is unset).
 */
void rtl_demod_maybe_update_resampler_after_rate_change(struct demod_state* demod, struct output_state* output,
                                                        int rtl_dsp_bw_hz);

/**
 * Refresh the TED SPS after a rate change, for the complex rate the
 * demodulator runs at (demod_state::complex_rate).
 *
 * @param demod                  Demodulator state.
 * @param opts                   Decoder options (mode flags); may be NULL.
 * @param output                 Output state; its rate stands in while no demodulator rate is set.
 * @param preserve_active_profile Non-zero keeps the symbol rate and level count the front end is
 *                               already on (set by the SPS hunt, the trunking engine, or the
 *                               operator) and recomputes only the timing SPS for the current
 *                               complex rate; zero seeds the profile from @p opts, which is the
 *                               stream-open default.
 */
void rtl_demod_maybe_refresh_ted_sps_after_rate_change(struct demod_state* demod, const dsd_opts* opts,
                                                       const struct output_state* output, int preserve_active_profile);

/**
 * Warn when symbol timing cannot run well at the final rate chain, for the active symbol profile.
 *
 * Called once the rate plan and the symbol profile are final (stream open, retune): CQPSK at a complex rate with no
 * whole number of samples per symbol (at least 2) cannot time symbols; the FSK decoder is judged at the rate
 * digital_resample hands it. Each warning names the DSP bandwidths that give the symbol rate a whole number. TETRA's
 * rate is warned about by its own checks.
 *
 * @param demod Demodulator state (complex_rate, symbol_rate_hz, output kind, digital_resample decision inputs).
 */
void rtl_demod_warn_symbol_timing(const struct demod_state* demod);

/**
 * Release resources owned by the demodulator state.
 *
 * @param demod Demodulator state to clean up.
 */
void rtl_demod_cleanup(struct demod_state* demod);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEMOD_CONFIG_H_ */
